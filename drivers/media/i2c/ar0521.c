// SPDX-License-Identifier: GPL-2.0
/*
 * ON Semiconductor AR0521 MIPI CSI-2 sensor driver
 *
 * Copyright (C) 2021 Sieć Badawcza Łukasiewicz
 * - Przemysłowy Instytut Automatyki i Pomiarów PIAP
 * Written by Krzysztof Hałasa
 *
 * Rockchip / DLCVCAM integration, RAW12 4-lane, AND9573 slave trigger.
 */

#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/ktime.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pwm.h>
#include <linux/regulator/consumer.h>
#include <linux/workqueue.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/videodev2.h>

#include <linux/rk-camera-module.h>

#include <media/media-entity.h>
#include <media/rk-camera-frame.h>
#include <media/v4l2-async.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-mediabus.h>
#include <media/v4l2-subdev.h>

#define DRIVER_VERSION				KERNEL_VERSION(0, 0x01, 0x00)
#define AR0521_NAME				"ar0521"

#define AR0521_EXTCLK_MIN			(10 * 1000 * 1000)
#define AR0521_EXTCLK_MAX			(48 * 1000 * 1000)
#define AR0521_EXTCLK_DEFAULT			27000000U
#define AR0521_EXTCLK_EXPECTED			AR0521_EXTCLK_DEFAULT

#define AR0521_PLL_MIN				(320 * 1000 * 1000)
#define AR0521_PLL_MAX				(1280 * 1000 * 1000)

/*
 * RAW12 Full, 27 MHz EXTCLK (same 1026 Mbps/lane MIPI link, 12-bit dividers):
 *   vt_pix=6, vt_sys=1, pre1=pre2=3, mult1=89, mult2=115,
 *   op_pix=12, op_sys=1.
 *
 * Effective clocks (27 MHz * Meff / pre, odd M used as M-1 = 88/114):
 *   PLL1 VCO = 27e6 * 88 / 3 = 792 MHz
 *   PLL2 VCO = 27e6 * 114 / 3 = 1026 MHz
 *   VT pix   = PLL2 / vt_pix = 1026 / 6 = 171.0 MHz
 *   Word clk = PLL2 / op_pix = 1026 / 12 = 85.5 MHz
 *   MIPI bitrate/lane = PLL2 VCO = 1026 Mbps
 *   V4L2 link_freq    = bitrate/2 = 513 MHz
 *   4-lane RAW12 pixel_rate = 1026e6 * 4 / 12 = 342.0 MHz = 2 * VT
 *
 * RAW12 0x0112 = 0x0C0C; 4-lane 0x31AE = 0x0204; ADC 12-bit 0x3F3E = 0x0001.
 */
#define AR0521_PLL_PRE				3U
#define AR0521_PLL1_MULT_REG			89U
#define AR0521_PLL2_MULT_REG			115U
#define AR0521_PLL1_MULT_EFF			(AR0521_PLL1_MULT_REG & ~1U)
#define AR0521_PLL2_MULT_EFF			(AR0521_PLL2_MULT_REG & ~1U)
#define AR0521_VT_PIX_CLK_DIV			6U
#define AR0521_VT_SYS_CLK_DIV			1U
#define AR0521_OP_PIX_CLK_DIV			12U
#define AR0521_OP_SYS_CLK_DIV			1U
#define AR0521_PLL1_VCO_HZ			792000000ULL
#define AR0521_PLL2_VCO_HZ			1026000000ULL
#define AR0521_VT_PIX_CLK_HZ			171000000ULL
#define AR0521_WORD_CLK_HZ			85500000ULL
#define AR0521_MIPI_BITRATE_PER_LANE_HZ		1026000000ULL
#define AR0521_LINK_FREQ_HZ			513000000LL
#define AR0521_PIXEL_RATE			342000000ULL
#define AR0521_PIXEL_RATE_MIN			(168 * 1000 * 1000ULL)
#define AR0521_PIXEL_RATE_MAX			(420 * 1000 * 1000ULL)
#define AR0521_NUM_DATA_LANES			4U
#define AR0521_BITS_PER_SAMPLE			12U

/*
 * AND9484 default window is 2600x1952 starting at (4,4). Product mode
 * 2592x1944 is a symmetric 8-pixel crop (4 per side). No official
 * 2592x1944 table is published.
 */
#define AR0521_NATIVE_LEFT			4U
#define AR0521_NATIVE_TOP			4U
#define AR0521_NATIVE_WIDTH			2600U
#define AR0521_NATIVE_HEIGHT			1952U
#define AR0521_WIDTH_MIN			8U
#define AR0521_HEIGHT_MIN			8U
#define AR0521_WIDTH_MAX			2592U
#define AR0521_HEIGHT_MAX			1944U
#define AR0521_DEFAULT_LEFT			8U
#define AR0521_DEFAULT_TOP			8U

/*
 * 12-bit ADC conversion requires >= 5300 LLPCK/total_width at 342 MHz pixel_rate
 * (~15.5 us/line, max ~32 fps at 2592x1944).
 * FLL = round(342.0e6 / (5300 * 30)) = 2150 (even). VBLANK = 2150 - 1944 = 206.
 * Actual fps = 342.0e6 / (5300 * 2150) ≈ 30.01 fps.
 */
#define AR0521_WIDTH_BLANKING_MIN		2708U
#define AR0521_HEIGHT_BLANKING_MIN		38U /* must be even */
#define AR0521_TOTAL_WIDTH_MIN			5300U
#define AR0521_TOTAL_HEIGHT_MAX			65535U
#define AR0521_CIT_MARGIN			4U
#define AR0521_MIN_FRAME_BLANK_LINES		28U

#define AR0521_DEFAULT_TOTAL_HEIGHT		2150U
#define AR0521_HEIGHT_BLANKING_DEFAULT		(AR0521_DEFAULT_TOTAL_HEIGHT - \
						 AR0521_HEIGHT_MAX)

/*
 * V4L2 analogue gain is Q8 (256 = 1x). Hardware mapping uses R0x305E
 * (AND9573 Table 2 / RR global_gain): 1x = 0x2000.
 *   [15:7] digital gain / 64, 0x40 = 1x
 *   [6:4]  analog_coarse
 *   [3:0]  analog_fine
 * Analog-only coverage is 1x..16x (digital held at 1x). Do not program
 * R0x3EC4 companions from Table 2. R0x3028 is SMIA analogue_gain_code,
 * not the product analog path.
 */
#define AR0521_ANA_GAIN_MIN			256U	/* 1x */
#define AR0521_ANA_GAIN_MAX			4096U	/* 16x */
#define AR0521_ANA_GAIN_STEP			1U
#define AR0521_ANA_GAIN_DEFAULT			256U	/* 1x */
#define AR0521_GLOBAL_GAIN_DG_1X		0x40
#define AR0521_GLOBAL_GAIN_DG_SHIFT		7
#define AR0521_GLOBAL_GAIN_COARSE_SHIFT		4
#define AR0521_GLOBAL_GAIN_FINE_MASK		0x0F
#define AR0521_GLOBAL_GAIN_COARSE_MASK		0x07

#define AR0521_MODEL_ID				0x0457
#define AR0521_REG_MODEL_ID			0x3000
#define AR0521_REG_REVISION			0x0002
#define AR0521_REG_CCP2_CHANNEL_MODE		0x0110
#define AR0521_REG_READ_STYLE			0x303E
#define AR0521_REG_COARSE_INTEGRATION2_TIME	0x3088
#define AR0521_REG_MIPI_INTERLEAVE_CTRL		0x31D8
#define AR0521_REG_MIPI_INTERLEAVE_CTRL2	0x3220
#define AR0521_REG_T1_T2_INTERVAL		0x3400

#define AR0521_REG_VT_PIX_CLK_DIV		0x0300
#define AR0521_REG_VT_SYS_CLK_DIV		0x0302
#define AR0521_REG_PRE_PLL_CLK_DIV		0x0304
#define AR0521_REG_PLL_MULTIPLIER		0x0306
#define AR0521_REG_OP_PIX_CLK_DIV		0x0308
#define AR0521_REG_OP_SYS_CLK_DIV		0x030A
#define AR0521_REG_FRAME_LENGTH_LINES		0x0340
#define AR0521_REG_LINE_LENGTH_PCK		0x0342
#define AR0521_REG_X_ADDR_START			0x0344
#define AR0521_REG_Y_ADDR_START			0x0346
#define AR0521_REG_X_ADDR_END			0x0348
#define AR0521_REG_Y_ADDR_END			0x034A
#define AR0521_REG_X_OUTPUT_SIZE			0x034C
#define AR0521_REG_Y_OUTPUT_SIZE			0x034E

#define AR0521_REG_COARSE_INTEGRATION_TIME	0x3012
#define AR0521_REG_FRAME_STATUS			0x303C
#define   AR0521_REG_FRAME_STATUS_STANDBY		  BIT(1)
#define AR0521_REG_ROW_SPEED			0x3016
#define AR0521_REG_RESET				0x301A
/* AND9573 RESET_REGISTER: 0x0218 standby, 0x021C streaming (bit2). */
#define   AR0521_REG_RESET_DEFAULTS		  0x0218
#define   AR0521_REG_RESET_GROUP_PARAM_HOLD	  0x8000
#define   AR0521_REG_RESET_GPI			  BIT(8)
#define   AR0521_REG_RESET_STREAM		  BIT(2)
#define   AR0521_REG_RESET_RESTART		  BIT(1)
#define   AR0521_REG_RESET_INIT			  BIT(0)

#define AR0521_REG_GPIO_GPO_1			0x30F8
#define AR0521_REG_GPIO_GPO_2			0x30FA
#define AR0521_REG_GPIO_CTRL2			0x3026
#define AR0521_REG_GROUPED_PARAMETER_HOLD	0x0104
#define AR0521_REG_GLOBAL_GAIN			0x305E
#define AR0521_REG_READ_MODE			0x3040
#define   AR0521_REG_READ_MODE_VERT_FLIP	  BIT(15)
#define   AR0521_REG_READ_MODE_HORIZ_MIRROR	  BIT(14)

#define AR0521_REG_HISPI_TEST_MODE		0x3066
#define AR0521_REG_HISPI_TEST_MODE_LP11		  0x0004
#define AR0521_REG_TEST_PATTERN_MODE		0x3070
#define AR0521_REG_SERIAL_FORMAT			0x31AE
#define AR0521_REG_SERIAL_FORMAT_MIPI		  0x0200
#define AR0521_REG_HISPI_TIMING			0x31BC
#define   AR0521_REG_HISPI_TIMING_CONT_TX_CLK	  BIT(15)
#define AR0521_REG_HISPI_CONTROL_STATUS		0x31C6
#define AR0521_REG_HISPI_CONTROL_STATUS_FRAMER_TEST_MODE_ENABLE 0x80
#define AR0521_REG_VD_TRIG_NEW_FRAME		0x3158
#define AR0521_REG_GLOBAL_SEQ_TRIGGER		0x315E
#define   AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR	  BIT(0)
#define   AR0521_REG_GLOBAL_SEQ_TRIGGER_BIT1	  BIT(1)
#define   AR0521_REG_GLOBAL_SEQ_TRIGGER_SCALE_MASK (BIT(5) | BIT(4))
#define AR0521_REG_GLOBAL_RST_END		0x3160
#define AR0521_REG_GLOBAL_READ_START		0x3166
#define AR0521_REG_GLOBAL_READ_START_HI		0x3168
/*
 * Non-bulb Triggered GRR: N_rst at 0x3160, 24-bit N_rd at 0x3166 +
 * 0x3168[7:0]. Scale code 0 (bits[5:4]=0) is 512 VT clocks/count.
 * Use VT pix 205.2 MHz, not the 410.4 MHz V4L2 pixel_rate.
 */
#define AR0521_GRR_N_RST			0x00EC
#define AR0521_GRR_SCALE			512U
#define AR0521_GRR_N_RD_MAX			0x00FFFFFFU
#define AR0521_TRIGGER_EXPOSURE_US_MAX		2000000U

#define AR0521_SLAVE_GPIO_GPO_1			0x0002
/*
 * AND9484 R0x3026 gpi_status:
 *   [15:13] standby_pin_select, [12:10] unused/RO, [9:7] trigger_pin_select,
 *   [6:4] saddr_pin_select, [3:0] gpi3..gpi0 status (RO).
 * Pin select encodings: 0=GPI0, 1=GPI1, 2=GPI2, 3=GPI3, 7=not controlled
 * (trigger/saddr). Trigger is an active-high VD input.
 *
 * AND9573 Table 7/8 maps Flash=GPI0, Shutter=GPI1, Trigger=GPI2.
 * AR0521/D pin table: FLASH package pin 39, TRIGGER package pin 51.
 *
 * Official recipes:
 *   p24 slave (GPIO0/FLASH VD): 0xFC70 -> trigger_pin_select=0 (GPI0/pin39)
 *   p23 GRR (TRIGGER pin VD):   0xFD70 -> trigger_pin_select=2 (GPI2/pin51)
 *
 * This board PWM (GPIO0_B5 / pwm1_ch1_m0) is wired to package pin 51
 * TRIGGER=GPI2, so the legacy PWM path uses 0xFD70. Software GRR must
 * disconnect this input: a high GPI2 otherwise prevents per-shot rearming.
 */
#define AR0521_GPI_PIN_GPI2			2
#define AR0521_GPI_PIN_NONE			7
#define AR0521_GPI_STANDBY_PIN_SELECT_SHIFT	13
#define AR0521_GPI_UNUSED_SHIFT			10
#define AR0521_GPI_TRIGGER_PIN_SELECT_SHIFT	7
#define AR0521_GPI_SADDR_PIN_SELECT_SHIFT	4
#define AR0521_SLAVE_GPIO_CTRL2			\
	((AR0521_GPI_PIN_NONE << AR0521_GPI_STANDBY_PIN_SELECT_SHIFT) | \
	 (AR0521_GPI_PIN_NONE << AR0521_GPI_UNUSED_SHIFT) | \
	 (AR0521_GPI_PIN_GPI2 << AR0521_GPI_TRIGGER_PIN_SELECT_SHIFT) | \
	 (AR0521_GPI_PIN_NONE << AR0521_GPI_SADDR_PIN_SELECT_SHIFT))
static_assert(AR0521_SLAVE_GPIO_CTRL2 == 0xFD70,
	      "slave gpi_status must be AND9573 p23 TRIGGER/GPI2 recipe");
#define AR0521_GRR_GPIO_CTRL2			\
	(AR0521_SLAVE_GPIO_CTRL2 | \
	 (AR0521_GPI_PIN_NONE << AR0521_GPI_TRIGGER_PIN_SELECT_SHIFT))
static_assert(AR0521_GRR_GPIO_CTRL2 == 0xFFF0,
	      "software GRR must not accept a pin trigger");
#define AR0521_SLAVE_VD_TRIG			0x8000

#define OF_CAMERA_PINCTRL_STATE_DEFAULT		"rockchip,camera_default"
#define OF_CAMERA_PINCTRL_STATE_SLEEP		"rockchip,camera_sleep"
#define OF_AR0521_TRIGGER_MODE			"trigger-mode"
#define OF_AR0521_TRIGGER_PULSE_US		"rockchip,trigger-pulse-us"
#define AR0521_TRIGGER_PULSE_US_DEFAULT		800U
#define AR0521_TRIGGER_PULSE_US_MIN		1U
#define AR0521_TRIGGER_PULSE_US_MAX		1000000U
#define AR0521_TRIGGER_PERIOD_NS_DEFAULT	10000000ULL
#define AR0521_TRIGGER_PERIOD_MARGIN_NS		10000000ULL

/*
 * CODA already owns USER_BASE+0x10e0. IMX296 uses +0x10d0. Pick an
 * unused 16-id window after DW100 (+0x1190).
 */
#define V4L2_CID_USER_AR0521_BASE		(V4L2_CID_USER_BASE + 0x11a0)
#define V4L2_CID_AR0521_OP_MODE			(V4L2_CID_USER_AR0521_BASE + 0x1)
#define V4L2_CID_AR0521_LIGHT_SOURCE_ENABLE	(V4L2_CID_USER_AR0521_BASE + 0x2)
#define V4L2_CID_AR0521_LIGHT_SOURCE_ACTIVE_LEVEL (V4L2_CID_USER_AR0521_BASE + 0x3)
#define V4L2_CID_AR0521_LIGHT_SOURCE_ADVANCE_US	(V4L2_CID_USER_AR0521_BASE + 0x4)
#define V4L2_CID_AR0521_LIGHT_SOURCE_OFF_DELAY_US (V4L2_CID_USER_AR0521_BASE + 0x5)
#define V4L2_CID_AR0521_TRIGGER_SHUTTER_MODE	(V4L2_CID_USER_AR0521_BASE + 0x6)

#define be					cpu_to_be16

enum ar0521_op_mode {
	AR0521_FREE_RUN = 0,
	AR0521_TRIGGER_ONE_SHOT = 1,
};

enum ar0521_trigger_shutter_mode {
	AR0521_TRIGGER_ERS = 0,
	AR0521_TRIGGER_GRR = 1,
};

static const char * const ar0521_trigger_shutter_mode_menu[] = {
	"ers",
	"grr",
};

static const char * const ar0521_supply_names[] = {
	"vdd_io",
	"vdd",
	"vaa",
};

enum ar0521_grr_phase {
	AR0521_GRR_IDLE,
	AR0521_GRR_WAIT_START,
	AR0521_GRR_WAIT_END,
	AR0521_GRR_DONE,
	AR0521_GRR_ERROR,
	AR0521_GRR_CLOSING,
};

enum ar0521_ers_phase {
	AR0521_ERS_IDLE,
	AR0521_ERS_WAIT_FS,
	AR0521_ERS_WAIT_FE,
	AR0521_ERS_WAIT_STANDBY,
	AR0521_ERS_CLOSING,
};

struct ar0521 {
	struct device *dev;
	struct i2c_client *client;
	struct clk *extclk;
	u32 extclk_freq;
	struct regulator *supplies[ARRAY_SIZE(ar0521_supply_names)];
	struct gpio_desc *reset_gpio;
	struct pwm_device *trigger_pwm;
	struct pinctrl *pinctrl;
	struct pinctrl_state *pins_default;
	struct pinctrl_state *pins_sleep;
	struct pinctrl_state *pins_active_high;
	struct mutex mutex; /* serialize streaming, controls, and trigger */
	/* Serialize gate I2C; the worker cannot take mutex while sysfs waits. */
	struct mutex grr_gate_lock;

	/* The sysfs transaction owns mutex through gate and light cleanup. */
	struct notifier_block grr_frame_notifier;
	struct completion grr_start;
	struct completion grr_end;
	struct completion grr_reclose;
	struct workqueue_struct *grr_reclose_wq;
	struct work_struct grr_reclose_work;
	spinlock_t grr_irq_lock;
	atomic_t grr_phase;
	atomic_t grr_released;
	atomic_t grr_release_requested;
	bool grr_rearm;
	bool grr_faulted;
	int grr_last_ret;
	int grr_reclose_ret;
	u64 grr_pwm_call_ns;
	u64 grr_start_ns;
	u64 grr_end_ns;
	u64 grr_release_ns;
	u64 grr_release_request_ns;
	u64 grr_reclose_ns;
	/* First failed gate only; cleanup must not overwrite its evidence. */
	u32 grr_gate_calls;
	u32 grr_gate_fail_call;
	u16 grr_gate_target;
	u16 grr_gate_actual;
	int grr_gate_write_ret;
	int grr_gate_read_ret;

	spinlock_t ers_irq_lock;
	atomic_t ers_phase;
	struct completion ers_fs;
	struct completion ers_fe;
	struct completion ers_off;
	struct work_struct ers_stream_off_work;
	bool ers_protocol_error;
	int ers_off_ret;
	int ers_cleanup_ret;
	int ers_last_ret;
	u32 ers_fs_count;
	u32 ers_fe_count;
	u64 ers_stream_on_ns;
	u64 ers_first_fs_ns;
	u64 ers_off_request_ns;
	u64 ers_first_fe_ns;
	u64 ers_standby_ns;

	bool streaming;
	bool power_on;
	bool sysfs_registered;
	bool seq_loaded;
	unsigned int lane_count;

	u8 hdr_mode;
	u8 hdr_vc_swap;
	u32 hdr_ratio;
	u16 hdr_mipi_ctrl2;

	enum rkmodule_sync_mode sync_mode;
	enum ar0521_op_mode active_mode;
	enum ar0521_op_mode pending_mode;
	u32 trigger_pulse_us;

	struct gpio_desc *light_source_gpio;
	bool light_source_enabled;
	bool light_source_active_level;
	u32 light_source_advance_us;
	u32 light_source_off_delay_us;

	struct v4l2_ctrl *light_source_enable_ctrl;
	struct v4l2_ctrl *light_source_active_level_ctrl;
	struct v4l2_ctrl *light_source_advance_us_ctrl;
	struct v4l2_ctrl *light_source_off_delay_us_ctrl;

	u32 module_index;
	const char *module_facing;
	const char *module_name;
	const char *len_name;

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_rect crop;
	struct v4l2_mbus_framefmt format;

	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *anal_gain;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *link_freq;
	struct v4l2_ctrl *pixel_rate;
	struct v4l2_ctrl *test_pattern;
	struct v4l2_ctrl *vflip;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *op_mode_ctrl;

	u16 saved_gpio_gpo_1;
	u16 saved_gpio_ctrl2;
	u16 saved_vd_trig;
	u16 saved_global_seq;
	u16 saved_reset;
	u16 saved_global_rst_end;
	u16 saved_global_read_start;
	u16 saved_global_read_start_hi;
	bool slave_backup_valid;
};

static inline struct ar0521 *to_ar0521(struct v4l2_subdev *sd)
{
	return container_of(sd, struct ar0521, sd);
}

static const char * const ar0521_test_pattern_menu[] = {
	"Disabled",
	"Solid color",
	"Color bars",
	"Faded color bars"
};

static const char * const ar0521_op_mode_menu[] = {
	"FREE_RUN",
	"XTRIG_ONE_SHOT",
};

static const s64 ar0521_link_freq_menu[] = {
	AR0521_LINK_FREQ_HZ,
};

static const u32 ar0521_mbus_codes[] = {
	MEDIA_BUS_FMT_SGRBG12_1X12,
	MEDIA_BUS_FMT_SRGGB12_1X12,
	MEDIA_BUS_FMT_SBGGR12_1X12,
	MEDIA_BUS_FMT_SGBRG12_1X12,
};

static const char *ar0521_op_mode_name(enum ar0521_op_mode mode)
{
	if (mode == AR0521_TRIGGER_ONE_SHOT)
		return "master_fast_trigger";
	return "free_run";
}

#define AR0521_BLS_12BIT_DEFAULT	0x2a

static atomic_t ar0521_fast_trigger_mode = ATOMIC_INIT(0);
static atomic_t ar0521_default_bls_12bit = ATOMIC_INIT(0);

bool ar0521_is_fast_trigger_active(void)
{
	return atomic_read(&ar0521_fast_trigger_mode) != 0;
}
EXPORT_SYMBOL_GPL(ar0521_is_fast_trigger_active);

u32 ar0521_get_default_bls_12bit(void)
{
	return (u32)atomic_read(&ar0521_default_bls_12bit);
}
EXPORT_SYMBOL_GPL(ar0521_get_default_bls_12bit);

static const char *ar0521_sync_mode_name(enum rkmodule_sync_mode mode)
{
	switch (mode) {
	case INTERNAL_MASTER_MODE:
		return "INTERNAL_MASTER";
	case EXTERNAL_MASTER_MODE:
		return "EXTERNAL_MASTER";
	case SLAVE_MODE:
		return "SLAVE";
	case NO_SYNC_MODE:
	default:
		return "NO_SYNC";
	}
}

static int ar0521_parse_run_mode(const char *buf, enum ar0521_op_mode *mode)
{
	if (sysfs_streq(buf, "free_run") ||
	    sysfs_streq(buf, "normal") ||
	    sysfs_streq(buf, "continuous") ||
	    sysfs_streq(buf, "0")) {
		*mode = AR0521_FREE_RUN;
		return 0;
	}

	if (sysfs_streq(buf, "master_fast_trigger") ||
	    sysfs_streq(buf, "fast_trigger") ||
	    sysfs_streq(buf, "xtrig_one_shot") ||
	    sysfs_streq(buf, "trigger") ||
	    sysfs_streq(buf, "1")) {
		*mode = AR0521_TRIGGER_ONE_SHOT;
		return 0;
	}

	return -EINVAL;
}

static struct ar0521 *ar0521_from_dev(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);

	if (!sd)
		return NULL;

	return to_ar0521(sd);
}

static struct pwm_device *ar0521_devm_pwm_get_optional(struct device *dev,
						       const char *con_id)
{
	struct pwm_device *pwm;
	int ret;

	pwm = devm_pwm_get(dev, con_id);
	if (IS_ERR(pwm)) {
		ret = PTR_ERR(pwm);
		if (ret == -ENODEV || ret == -ENOENT)
			return NULL;
		return pwm;
	}

	return pwm;
}

static u64 ar0521_pwm_period_ns(struct pwm_device *pwm)
{
	struct pwm_state state;
	struct pwm_args args;

	if (!pwm)
		return AR0521_TRIGGER_PERIOD_NS_DEFAULT;

	pwm_get_state(pwm, &state);
	if (state.period)
		return state.period;

	pwm_get_args(pwm, &args);
	return args.period ? args.period : AR0521_TRIGGER_PERIOD_NS_DEFAULT;
}

static u64 ar0521_trigger_period_ns(u64 pulse_ns, u64 base_period_ns)
{
	u64 min_period_ns = pulse_ns + AR0521_TRIGGER_PERIOD_MARGIN_NS;

	if (base_period_ns < AR0521_TRIGGER_PERIOD_NS_DEFAULT)
		base_period_ns = AR0521_TRIGGER_PERIOD_NS_DEFAULT;

	return max(base_period_ns, min_period_ns);
}

static int ar0521_init_trigger_pwm(struct ar0521 *sensor)
{
	struct pwm_state state = { 0 };
	u64 pulse_ns;
	int ret;

	if (!sensor->trigger_pwm)
		return 0;

	pulse_ns = (u64)sensor->trigger_pulse_us * 1000ULL;
	state.period = ar0521_trigger_period_ns(pulse_ns,
						ar0521_pwm_period_ns(sensor->trigger_pwm));
	state.duty_cycle = 0;
	state.polarity = PWM_POLARITY_NORMAL;
	state.enabled = true;
	/* Call only with the sensor in reset/standby or its VD input isolated.
	 * Rockchip selects active pinctrl only when enabled. Prime low at 0%
	 * before disabling so the next pulse starts with a fresh counter.
	 */
	ret = pwm_apply_state(sensor->trigger_pwm, &state);
	if (ret)
		return ret;

	/* Disabled output is not guaranteed low; ERS entry checks GPI2. */
	state.enabled = false;
	return pwm_apply_state(sensor->trigger_pwm, &state);
}

static void ar0521_disable_trigger_pwm(void *data)
{
	pwm_disable(data);
}

static int ar0521_light_source_value_locked(struct ar0521 *sensor, bool on)
{
	return on ? sensor->light_source_active_level :
		    !sensor->light_source_active_level;
}

static int ar0521_light_source_apply_pinctrl_locked(struct ar0521 *sensor)
{
	struct pinctrl_state *state;

	if (!sensor->pinctrl)
		return 0;

	state = sensor->light_source_active_level ? sensor->pins_active_high
						  : sensor->pins_default;
	if (!state)
		return 0;

	return pinctrl_select_state(sensor->pinctrl, state);
}

static void ar0521_light_source_set_locked(struct ar0521 *sensor, bool on)
{
	if (!sensor->light_source_gpio)
		return;

	gpiod_set_value(sensor->light_source_gpio,
			ar0521_light_source_value_locked(sensor, on));
}

static int ar0521_light_source_init_locked(struct ar0521 *sensor)
{
	int idle_value;
	int ret;

	if (!sensor->light_source_gpio)
		return 0;

	ret = ar0521_light_source_apply_pinctrl_locked(sensor);
	if (ret)
		dev_dbg(sensor->dev,
			"failed to select light source pinctrl state (%d)\n", ret);

	idle_value = ar0521_light_source_value_locked(sensor, false);
	ret = gpiod_direction_output(sensor->light_source_gpio, idle_value);
	if (ret) {
		dev_err(sensor->dev,
			"failed to set light source gpio direction (%d)\n", ret);
		return ret;
	}

	ar0521_light_source_set_locked(sensor, false);
	return 0;
}

static void ar0521_sleep_us(u32 us)
{
	if (!us)
		return;
	if (us <= 1000)
		udelay(us);
	else
		usleep_range(us, us + max_t(u32, 20U, us / 10U));
}

static int ar0521_write_regs(struct ar0521 *sensor, const __be16 *data,
			     unsigned int count)
{
	struct i2c_client *client = sensor->client;
	struct i2c_msg msg;
	int ret;

	msg.addr = client->addr;
	msg.flags = client->flags;
	msg.buf = (u8 *)data;
	msg.len = count * sizeof(*data);

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret != 1) {
		if (ret >= 0)
			ret = -EIO;
		dev_err(sensor->dev, "I2C write error %d\n", ret);
		return ret;
	}

	return 0;
}

static int ar0521_write_reg(struct ar0521 *sensor, u16 reg, u16 val)
{
	__be16 buf[2] = { be(reg), be(val) };

	return ar0521_write_regs(sensor, buf, 2);
}

static int ar0521_write_reg8(struct ar0521 *sensor, u16 reg, u8 val)
{
	struct i2c_client *client = sensor->client;
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	struct i2c_msg msg = {
		.addr = client->addr,
		.flags = client->flags,
		.len = sizeof(buf),
		.buf = buf,
	};
	int ret;

	ret = i2c_transfer(client->adapter, &msg, 1);
	if (ret != 1) {
		if (ret >= 0)
			ret = -EIO;
		dev_err(sensor->dev, "I2C write8 0x%04x error %d\n", reg, ret);
		return ret;
	}

	return 0;
}

static int ar0521_read_reg(struct ar0521 *sensor, u16 reg, u16 *val)
{
	struct i2c_client *client = sensor->client;
	__be16 addr = be(reg);
	__be16 data = 0;
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = client->flags,
			.len = sizeof(addr),
			.buf = (u8 *)&addr,
		},
		{
			.addr = client->addr,
			.flags = client->flags | I2C_M_RD,
			.len = sizeof(data),
			.buf = (u8 *)&data,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, 2);
	if (ret != 2) {
		if (ret >= 0)
			ret = -EIO;
		dev_err(sensor->dev, "I2C read 0x%04x failed: %d\n", reg, ret);
		return ret;
	}

	*val = be16_to_cpu(data);
	return 0;
}

static int ar0521_update_bits(struct ar0521 *sensor, u16 reg, u16 mask, u16 val)
{
	u16 cur;
	int ret;

	ret = ar0521_read_reg(sensor, reg, &cur);
	if (ret)
		return ret;

	cur = (cur & ~mask) | (val & mask);
	return ar0521_write_reg(sensor, reg, cur);
}

static int ar0521_group_hold(struct ar0521 *sensor, bool hold)
{
	/*
	 * 0x0104 is an 8-bit SMIA grouped_parameter_hold alias (0x301A[15]).
	 * A 16-bit write spills into 0x0105 (mask_corrupted_frames / 0x301A[9])
	 * and clears bad-frame masking on release.
	 */
	return ar0521_write_reg8(sensor, AR0521_REG_GROUPED_PARAMETER_HOLD,
				 hold ? 1 : 0);
}

static u32 ar0521_mbus_code(const struct ar0521 *sensor)
{
	unsigned int i = 0;

	if (sensor->vflip && sensor->hflip)
		i = (sensor->vflip->val ? 2 : 0) | (sensor->hflip->val ? 1 : 0);

	return ar0521_mbus_codes[i];
}

/*
 * V4L2 default queries reuse p_new (ctrl->val). Outside the control's
 * own setter, restore timings from the committed value in p_cur.
 */
static u32 ar0521_total_width_locked(const struct ar0521 *sensor)
{
	u32 width = sensor->format.width;
	u32 hblank = sensor->hblank ? sensor->hblank->cur.val :
				      AR0521_WIDTH_BLANKING_MIN;

	return max(width + hblank, AR0521_TOTAL_WIDTH_MIN);
}

static u32 ar0521_total_height_locked(const struct ar0521 *sensor)
{
	u32 height = sensor->format.height;
	u32 vblank = sensor->vblank ? sensor->vblank->cur.val :
				      AR0521_HEIGHT_BLANKING_MIN;

	return min_t(u32, height + vblank, AR0521_TOTAL_HEIGHT_MAX);
}

static u64 ar0521_line_period_ns(const struct ar0521 *sensor)
{
	u32 total_width = ar0521_total_width_locked(sensor);

	/*
	 * 0x0342 is programmed with total_width (3164 at full FOV). That
	 * value is "twice the pixel-clocks-per-line" in the RR, so line
	 * time is total_width / (2 * vt) = total_width / PIXEL_RATE.
	 */
	return DIV_ROUND_CLOSEST_ULL((u64)total_width * 1000000000ULL,
				     AR0521_PIXEL_RATE);
}

static u32 ar0521_lines_to_exposure_us(const struct ar0521 *sensor, u32 lines)
{
	u64 exposure_ns = (u64)lines * ar0521_line_period_ns(sensor);

	return max_t(u32, 1, DIV_ROUND_CLOSEST_ULL(exposure_ns, 1000));
}

static u32 ar0521_exposure_us_to_lines_locked(struct ar0521 *sensor,
					      u32 exposure_us, u32 frame_lines)
{
	u64 request_ns = (u64)exposure_us * 1000ULL;
	u64 line_ns = ar0521_line_period_ns(sensor);
	u32 lines;
	u32 max_lines;

	max_lines = frame_lines > AR0521_CIT_MARGIN ?
		    frame_lines - AR0521_CIT_MARGIN : 1;
	lines = max_t(u32, 1, DIV_ROUND_CLOSEST_ULL(request_ns, line_ns));
	return clamp_t(u32, lines, 1, max_lines);
}

static enum ar0521_op_mode ar0521_ctrl_mode_locked(const struct ar0521 *sensor)
{
	return sensor->streaming ? sensor->active_mode : sensor->pending_mode;
}

static u32 ar0521_grr_min_exposure_us(void)
{
	/* Smallest integer us whose rounded GRR delta is at least 1. */
	return max_t(u32, 1,
		     DIV_ROUND_UP_ULL((u64)AR0521_GRR_SCALE * 1000000ULL,
				      2ULL * AR0521_VT_PIX_CLK_HZ));
}

static u32 ar0521_grr_exposure_us_to_n_rd(u32 exposure_us)
{
	u64 delta;
	u32 span = AR0521_GRR_N_RD_MAX - AR0521_GRR_N_RST;

	delta = DIV_ROUND_CLOSEST_ULL((u64)exposure_us * AR0521_VT_PIX_CLK_HZ,
				      (u64)AR0521_GRR_SCALE * 1000000ULL);
	if (delta < 1)
		delta = 1;
	if (delta > span)
		return AR0521_GRR_N_RD_MAX;
	return AR0521_GRR_N_RST + (u32)delta;
}

static int ar0521_write_grr_n_rd_locked(struct ar0521 *sensor, u32 n_rd)
{
	__be16 regs[] = {
		be(AR0521_REG_GLOBAL_READ_START),
		be(n_rd & 0xFFFF),
		be((n_rd >> 16) & 0xFF)
	};

	return ar0521_write_regs(sensor, regs, ARRAY_SIZE(regs));
}

static int ar0521_apply_grr_timing_locked(struct ar0521 *sensor, u32 exposure_us)
{
	int ret;

	ret = ar0521_write_reg(sensor, AR0521_REG_GLOBAL_RST_END,
			       AR0521_GRR_N_RST);
	if (ret)
		return ret;
	return ar0521_write_grr_n_rd_locked(sensor,
					    ar0521_grr_exposure_us_to_n_rd(exposure_us));
}

static int ar0521_config_grr_seq_trigger_locked(struct ar0521 *sensor)
{
	u16 mask = AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR |
		   AR0521_REG_GLOBAL_SEQ_TRIGGER_BIT1 |
		   AR0521_REG_GLOBAL_SEQ_TRIGGER_SCALE_MASK;
	u16 val = AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR;

	return ar0521_update_bits(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER,
				  mask, val);
}

static u32 ar0521_align_vblank_even(u32 vblank)
{
	if (vblank <= AR0521_HEIGHT_BLANKING_MIN)
		return AR0521_HEIGHT_BLANKING_MIN;
	return AR0521_HEIGHT_BLANKING_MIN +
	       (((vblank - AR0521_HEIGHT_BLANKING_MIN) / 2U) * 2U);
}

static void ar0521_update_vblank_range_locked(struct ar0521 *sensor)
{
	u32 raw_max;
	u32 max_vblank;
	u32 def_vblank;

	if (!sensor->vblank)
		return;

	raw_max = AR0521_TOTAL_HEIGHT_MAX > sensor->format.height ?
		  AR0521_TOTAL_HEIGHT_MAX - sensor->format.height :
		  AR0521_HEIGHT_BLANKING_MIN;
	max_vblank = ar0521_align_vblank_even(raw_max);
	def_vblank = ar0521_align_vblank_even(
		clamp_val(AR0521_HEIGHT_BLANKING_DEFAULT,
			  AR0521_HEIGHT_BLANKING_MIN, max_vblank));
	__v4l2_ctrl_modify_range(sensor->vblank, AR0521_HEIGHT_BLANKING_MIN,
				 max_vblank, 2, def_vblank);
}

/*
 * GRR gate release truncates interleaved frames even with valid T1/T2.
 * Keep the requested shutter for readback and the next linear stream.
 * HDR one-shot uses ERS from standby through frame completion.
 */
static bool ar0521_use_grr(const struct ar0521 *sensor)
{
	return sensor->grr_rearm && !sensor->hdr_mode;
}

static void ar0521_update_exposure_range_locked(struct ar0521 *sensor,
						enum ar0521_op_mode mode,
						u32 vblank)
{
	u32 min_us;
	u32 max_us;
	u32 def_us;

	if (!sensor->exposure)
		return;

	if (mode == AR0521_TRIGGER_ONE_SHOT && ar0521_use_grr(sensor)) {
		min_us = ar0521_grr_min_exposure_us();
		max_us = AR0521_TRIGGER_EXPOSURE_US_MAX;
	} else if (mode == AR0521_TRIGGER_ONE_SHOT) {
		min_us = ar0521_lines_to_exposure_us(sensor, 1);
		max_us = ar0521_lines_to_exposure_us(
			sensor, AR0521_TOTAL_HEIGHT_MAX - AR0521_CIT_MARGIN);
	} else {
		u32 frame_lines = sensor->format.height + vblank;
		u32 max_lines = frame_lines > AR0521_CIT_MARGIN ?
				frame_lines - AR0521_CIT_MARGIN : 1;

		min_us = ar0521_lines_to_exposure_us(sensor, 1);
		max_us = ar0521_lines_to_exposure_us(sensor, max_lines);
	}

	def_us = clamp_val(ar0521_lines_to_exposure_us(sensor, 360),
			   min_us, max_us);
	__v4l2_ctrl_modify_range(sensor->exposure, min_us, max_us, 1, def_us);
}

static void ar0521_setup_hblank(struct ar0521 *sensor, unsigned int width)
{
	unsigned int min_total = max(width + AR0521_WIDTH_BLANKING_MIN,
				     AR0521_TOTAL_WIDTH_MIN);
	unsigned int hblank = min_total - width;

	if (!sensor->hblank) {
		sensor->hblank = v4l2_ctrl_new_std(&sensor->ctrls, NULL,
						   V4L2_CID_HBLANK, hblank,
						   hblank, 1, hblank);
		if (sensor->hblank)
			sensor->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	} else {
		__v4l2_ctrl_modify_range(sensor->hblank, hblank, hblank, 1,
					 hblank);
	}
}

static void ar0521_update_ctrl_visibility_locked(struct ar0521 *sensor,
						 enum ar0521_op_mode mode)
{
	/* Exposure/VBLANK apply in both FREE_RUN and TRIGGER. */
	if (sensor->exposure)
		v4l2_ctrl_activate(sensor->exposure, true);
	if (sensor->vblank)
		v4l2_ctrl_activate(sensor->vblank, true);
}

static struct v4l2_rect *
ar0521_get_pad_crop(struct ar0521 *sensor, struct v4l2_subdev_state *state,
		    unsigned int pad, enum v4l2_subdev_format_whence which)
{
	switch (which) {
	case V4L2_SUBDEV_FORMAT_TRY:
		return v4l2_subdev_get_try_crop(&sensor->sd, state, pad);
	case V4L2_SUBDEV_FORMAT_ACTIVE:
		return &sensor->crop;
	}

	return NULL;
}

static struct v4l2_mbus_framefmt *
ar0521_get_pad_format(struct ar0521 *sensor, struct v4l2_subdev_state *state,
		      unsigned int pad, enum v4l2_subdev_format_whence which)
{
	switch (which) {
	case V4L2_SUBDEV_FORMAT_TRY:
		return v4l2_subdev_get_try_format(&sensor->sd, state, pad);
	case V4L2_SUBDEV_FORMAT_ACTIVE:
		return &sensor->format;
	}

	return NULL;
}

static void ar0521_get_module_inf(struct ar0521 *sensor, struct rkmodule_inf *inf)
{
	memset(inf, 0, sizeof(*inf));
	strscpy(inf->base.sensor, AR0521_NAME, sizeof(inf->base.sensor));
	strscpy(inf->base.module, sensor->module_name, sizeof(inf->base.module));
	strscpy(inf->base.lens, sensor->len_name, sizeof(inf->base.lens));
}

static int ar0521_set_geometry(struct ar0521 *sensor)
{
	u16 x = sensor->crop.left;
	u16 y = sensor->crop.top;
	u16 width = sensor->format.width;
	u16 height = sensor->format.height;
	u16 total_width = ar0521_total_width_locked(sensor);
	u16 total_height = height + (sensor->vblank ? sensor->vblank->cur.val :
						      AR0521_HEIGHT_BLANKING_MIN);
	__be16 regs[] = {
		be(AR0521_REG_FRAME_LENGTH_LINES),
		be(total_height),
		be(total_width),
		be(x),
		be(y),
		be(x + width - 1),
		be(y + height - 1),
		be(width),
		be(height)
	};

	return ar0521_write_regs(sensor, regs, ARRAY_SIZE(regs));
}

static int ar0521_write_pll(struct ar0521 *sensor)
{
	/* RAW12 Full: 0x0300=6, 0x0308=12, 0x0304=0x0303, 0x0306=0x7359. */
	__be16 pll_regs[] = {
		be(AR0521_REG_VT_PIX_CLK_DIV),
		be(AR0521_VT_PIX_CLK_DIV),
		be(AR0521_VT_SYS_CLK_DIV),
		be((AR0521_PLL_PRE << 8) | AR0521_PLL_PRE),
		be((AR0521_PLL2_MULT_REG << 8) | AR0521_PLL1_MULT_REG),
		be(AR0521_OP_PIX_CLK_DIV),
		be(AR0521_OP_SYS_CLK_DIV)
	};

	return ar0521_write_regs(sensor, pll_regs, ARRAY_SIZE(pll_regs));
}

static u16 ar0521_q8_to_global_gain(u32 gain_q8)
{
	u32 coarse;
	u32 remainder_q8;
	u32 fine;

	gain_q8 = clamp_t(u32, gain_q8, AR0521_ANA_GAIN_MIN, AR0521_ANA_GAIN_MAX);

	/*
	 * Analog coarse is a power-of-two stage (1/2/4/8/16). Fine is a
	 * 4-bit linear fraction of that stage. Digital stays at 1x (0x40).
	 * Integer stages match AND9573 Table 2 with digital = 1x:
	 * 1x=0x2000, 2x=0x2010, 4x=0x2020, 8x=0x2030, 16x=0x2040.
	 */
	if (gain_q8 >= 4096)
		coarse = 4;
	else if (gain_q8 >= 2048)
		coarse = 3;
	else if (gain_q8 >= 1024)
		coarse = 2;
	else if (gain_q8 >= 512)
		coarse = 1;
	else
		coarse = 0;

	remainder_q8 = gain_q8 - (256U << coarse);
	fine = DIV_ROUND_CLOSEST(remainder_q8 << 4, 256U << coarse);
	if (fine > AR0521_GLOBAL_GAIN_FINE_MASK) {
		if (coarse < AR0521_GLOBAL_GAIN_COARSE_MASK) {
			coarse++;
			fine = 0;
		} else {
			fine = AR0521_GLOBAL_GAIN_FINE_MASK;
		}
	}

	return (AR0521_GLOBAL_GAIN_DG_1X << AR0521_GLOBAL_GAIN_DG_SHIFT) |
	       ((coarse & AR0521_GLOBAL_GAIN_COARSE_MASK) <<
		AR0521_GLOBAL_GAIN_COARSE_SHIFT) |
	       (fine & AR0521_GLOBAL_GAIN_FINE_MASK);
}

static int ar0521_apply_analog_gain_locked(struct ar0521 *sensor, u32 value)
{
	return ar0521_write_reg(sensor, AR0521_REG_GLOBAL_GAIN,
				ar0521_q8_to_global_gain(value));
}

static int ar0521_apply_flip_locked(struct ar0521 *sensor)
{
	u16 val = 0;

	if (sensor->vflip && sensor->vflip->val)
		val |= AR0521_REG_READ_MODE_VERT_FLIP;
	if (sensor->hflip && sensor->hflip->val)
		val |= AR0521_REG_READ_MODE_HORIZ_MIRROR;

	return ar0521_update_bits(sensor, AR0521_REG_READ_MODE,
				  AR0521_REG_READ_MODE_VERT_FLIP |
				  AR0521_REG_READ_MODE_HORIZ_MIRROR, val);
}

static int ar0521_apply_test_pattern_locked(struct ar0521 *sensor, u32 value)
{
	return ar0521_write_reg(sensor, AR0521_REG_TEST_PATTERN_MODE, value);
}

static int ar0521_apply_vblank_locked(struct ar0521 *sensor, u32 vblank)
{
	u16 total_height = sensor->format.height + vblank;

	return ar0521_write_reg(sensor, AR0521_REG_FRAME_LENGTH_LINES,
				total_height);
}

static int ar0521_apply_hdr_exposure_locked(struct ar0521 *sensor,
					    u32 frame_lines,
					    u32 exposure_us)
{
	u64 row_time_hdr_ns = 2ULL * ar0521_line_period_ns(sensor);
	u32 ratio = clamp_t(u32, sensor->hdr_ratio, 2U, 64U);
	u32 cit_t1, cit_t2, interval, min_fll, fll;
	int ret;

	cit_t1 = DIV_ROUND_CLOSEST_ULL((u64)exposure_us * 1000ULL,
				       row_time_hdr_ns);
	cit_t1 = clamp_t(u32, cit_t1, 8U, 60000U);
	cit_t2 = max_t(u32, 4U, cit_t1 / ratio);
	if (cit_t2 >= cit_t1)
		cit_t2 = max_t(u32, 1U, cit_t1 - 1U);
	interval = cit_t2 + 4U;
	min_fll = max_t(u32, sensor->format.height + interval + 28U,
			cit_t1 + interval + 4U);
	fll = clamp_t(u32, max_t(u32, frame_lines, min_fll),
		      min_fll, AR0521_TOTAL_HEIGHT_MAX & ~1U);
	fll = min_t(u32, (fll + 1U) & ~1U, AR0521_TOTAL_HEIGHT_MAX & ~1U);

	ret = ar0521_write_reg(sensor, AR0521_REG_FRAME_LENGTH_LINES, fll);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_T1_T2_INTERVAL, interval);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_COARSE_INTEGRATION_TIME,
			       cit_t1);
	if (ret)
		return ret;
	return ar0521_write_reg(sensor, AR0521_REG_COARSE_INTEGRATION2_TIME,
				cit_t2);
}

static int ar0521_apply_exposure_for_vblank_locked(struct ar0521 *sensor,
						   enum ar0521_op_mode mode,
						   u32 vblank,
						   u32 exposure_us)
{
	u32 frame_lines = sensor->format.height + vblank;
	u32 lines, min_fll, max_lines;
	bool grr_trigger = mode == AR0521_TRIGGER_ONE_SHOT &&
			   ar0521_use_grr(sensor);
	int ret;

	if (sensor->hdr_mode)
		return ar0521_apply_hdr_exposure_locked(sensor, frame_lines,
							exposure_us);

	if (!grr_trigger) {
		u64 request_ns = (u64)exposure_us * 1000ULL;

		lines = max_t(u32, 1,
			      DIV_ROUND_CLOSEST_ULL(request_ns,
						    ar0521_line_period_ns(sensor)));
		max_lines = (AR0521_TOTAL_HEIGHT_MAX & ~1U) - AR0521_CIT_MARGIN;
		lines = min_t(u32, lines, max_lines);
	} else {
		lines = ar0521_exposure_us_to_lines_locked(sensor, exposure_us,
							   frame_lines);
	}
	min_fll = lines + AR0521_CIT_MARGIN;

	/* ERS grows FLL; GRR keeps 0x3012 inside the current FLL-4. */
	if (!grr_trigger && frame_lines < min_fll) {
		frame_lines = min_t(u32, (min_fll + 1U) & ~1U,
				    AR0521_TOTAL_HEIGHT_MAX & ~1U);
		ret = ar0521_write_reg(sensor, AR0521_REG_FRAME_LENGTH_LINES,
				       frame_lines);
		if (ret)
			return ret;
	}

	return ar0521_write_reg(sensor, AR0521_REG_COARSE_INTEGRATION_TIME,
				lines);
}

static int ar0521_apply_exposure_locked(struct ar0521 *sensor,
					enum ar0521_op_mode mode,
					u32 exposure_us)
{
	u32 vblank = sensor->vblank ? sensor->vblank->cur.val :
				      AR0521_HEIGHT_BLANKING_MIN;

	return ar0521_apply_exposure_for_vblank_locked(sensor, mode, vblank,
							exposure_us);
}

static int ar0521_stream_bit(struct ar0521 *sensor, bool on)
{
	return ar0521_update_bits(sensor, AR0521_REG_RESET,
				  AR0521_REG_RESET_STREAM,
				  on ? AR0521_REG_RESET_STREAM : 0);
}

static int ar0521_read_timing_locked(struct ar0521 *sensor,
				     u64 *frame_us, u64 *exposure_us)
{
	u16 frame_lines, line_length, integration_lines;
	u64 scale = sensor->hdr_mode ? 2000000ULL : 1000000ULL;
	int ret;

	/* Use programmed timing: ERS exposure can extend FLL beyond VBLANK. */
	ret = ar0521_read_reg(sensor, AR0521_REG_FRAME_LENGTH_LINES, &frame_lines);
	if (ret)
		return ret;
	ret = ar0521_read_reg(sensor, AR0521_REG_LINE_LENGTH_PCK, &line_length);
	if (ret)
		return ret;
	ret = ar0521_read_reg(sensor, AR0521_REG_COARSE_INTEGRATION_TIME,
			      &integration_lines);
	if (ret)
		return ret;
	*frame_us = DIV_ROUND_UP_ULL((u64)line_length * frame_lines * scale,
				     AR0521_PIXEL_RATE);
	*exposure_us = DIV_ROUND_UP_ULL((u64)line_length * integration_lines * scale,
					AR0521_PIXEL_RATE);
	*exposure_us = max_t(u64, *exposure_us, sensor->exposure->cur.val);
	return 0;
}

static int ar0521_wait_standby_locked(struct ar0521 *sensor)
{
	u64 frame_us, exposure_us, deadline;
	u16 status;
	int ret;

	ret = ar0521_read_timing_locked(sensor, &frame_us, &exposure_us);
	if (ret)
		return ret;
	/* Allow a frame plus the longer integration/frame period, and 10ms I2C margin. */
	deadline = ktime_get_ns() +
		(frame_us + max(frame_us, exposure_us) + 10000ULL) * 1000ULL;

	/* RR p53: 303C[1], not framesync[0], confirms actual soft standby. */
	for (;;) {
		ret = ar0521_read_reg(sensor, AR0521_REG_FRAME_STATUS, &status);
		if (ret)
			return ret;
		if (status & AR0521_REG_FRAME_STATUS_STANDBY)
			return 0;
		if (ktime_get_ns() >= deadline)
			return -ETIMEDOUT;
		usleep_range(1000, 2000);
	}
}

static int ar0521_restore_slave_backup_locked(struct ar0521 *sensor)
{
	int ret;

	if (!sensor->slave_backup_valid)
		return 0;

	ret = ar0521_write_reg(sensor, AR0521_REG_GPIO_GPO_1,
			       sensor->saved_gpio_gpo_1);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_GPIO_CTRL2,
			       sensor->saved_gpio_ctrl2);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME,
			       sensor->saved_vd_trig);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER,
			       sensor->saved_global_seq);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_GLOBAL_RST_END,
			       sensor->saved_global_rst_end);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_GLOBAL_READ_START,
			       sensor->saved_global_read_start);
	if (ret)
		return ret;
	ret = ar0521_write_reg(sensor, AR0521_REG_GLOBAL_READ_START_HI,
			       sensor->saved_global_read_start_hi);
	if (ret)
		return ret;

	return ar0521_update_bits(sensor, AR0521_REG_RESET,
				  AR0521_REG_RESET_GPI,
				  sensor->saved_reset & AR0521_REG_RESET_GPI);
}

static int ar0521_enter_slave_locked(struct ar0521 *sensor)
{
	u16 gpio;
	int ret;
	int rb;

	if (!sensor->slave_backup_valid) {
		ret = ar0521_read_reg(sensor, AR0521_REG_GPIO_GPO_1,
				      &sensor->saved_gpio_gpo_1);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_GPIO_CTRL2,
				      &sensor->saved_gpio_ctrl2);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME,
				      &sensor->saved_vd_trig);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER,
				      &sensor->saved_global_seq);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_RESET,
				      &sensor->saved_reset);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_RST_END,
				      &sensor->saved_global_rst_end);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_READ_START,
				      &sensor->saved_global_read_start);
		if (ret)
			return ret;
		ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_READ_START_HI,
				      &sensor->saved_global_read_start_hi);
		if (ret)
			return ret;
		sensor->slave_backup_valid = true;
	}

	/* Caller confirms standby and enables stream only after all configuration.
	 * Software GRR isolates the PWM input; only the legacy path uses GPI2.
	 */
	ret = ar0521_write_reg(sensor, AR0521_REG_GPIO_GPO_1,
			       AR0521_SLAVE_GPIO_GPO_1);
	if (ret)
		goto rollback;
	ret = ar0521_update_bits(sensor, AR0521_REG_RESET,
				 AR0521_REG_RESET_GPI, AR0521_REG_RESET_GPI);
	if (ret)
		goto rollback;
	ret = ar0521_write_reg(sensor, AR0521_REG_GPIO_CTRL2,
			       AR0521_GRR_GPIO_CTRL2);
	if (ret)
		goto rollback;
	ret = ar0521_write_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME,
			       AR0521_SLAVE_VD_TRIG);
	if (ret)
		goto rollback;
	ret = ar0521_config_grr_seq_trigger_locked(sensor);
	if (ret)
		goto rollback;
	ret = ar0521_apply_grr_timing_locked(sensor, sensor->exposure->cur.val);
	if (ret)
		goto rollback;
	if (!sensor->grr_rearm) {
		/* Prepare after every stream start/resume and hot switch. Keep VD
		 * disconnected through PWM reconfiguration; reconnect only low.
		 */
		ret = ar0521_init_trigger_pwm(sensor);
		if (ret)
			goto rollback;
		if (sensor->trigger_pwm) {
			ret = ar0521_read_reg(sensor, AR0521_REG_GPIO_CTRL2, &gpio);
			if (ret)
				goto rollback;
			if (gpio & BIT(AR0521_GPI_PIN_GPI2)) {
				ret = -EIO;
				goto rollback;
			}
		}
		ret = ar0521_write_reg(sensor, AR0521_REG_GPIO_CTRL2,
				       AR0521_SLAVE_GPIO_CTRL2);
		if (ret)
			goto rollback;
	}

	return 0;

rollback:
	rb = ar0521_restore_slave_backup_locked(sensor);
	if (rb) {
		dev_err(sensor->dev,
			"enter_slave rollback restore failed (%d)\n", rb);
	} else {
		sensor->slave_backup_valid = false;
	}
	return ret;
}

static int ar0521_exit_slave_locked(struct ar0521 *sensor)
{
	int ret;

	if (!sensor->slave_backup_valid)
		return 0;

	/* Caller must confirm standby before restoring the previous profile. */
	ret = ar0521_restore_slave_backup_locked(sensor);
	if (ret)
		return ret;

	sensor->slave_backup_valid = false;
	return 0;
}

static int ar0521_config_ers_locked(struct ar0521 *sensor)
{
	int ret;

	ret = ar0521_write_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME, 0);
	if (ret)
		return ret;
	return ar0521_write_reg(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER, 0);
}

static int ar0521_apply_mode_regs_locked(struct ar0521 *sensor,
					 enum ar0521_op_mode mode)
{
	if (mode == AR0521_TRIGGER_ONE_SHOT && ar0521_use_grr(sensor))
		return ar0521_enter_slave_locked(sensor);
	if (mode == AR0521_TRIGGER_ONE_SHOT)
		return ar0521_config_ers_locked(sensor);

	return ar0521_exit_slave_locked(sensor);
}

static int ar0521_restore_ctrls_for_mode_locked(struct ar0521 *sensor,
						enum ar0521_op_mode mode)
{
	int ret;

	ret = ar0521_group_hold(sensor, true);
	if (ret)
		return ret;

	ret = ar0521_apply_analog_gain_locked(sensor, sensor->anal_gain->cur.val);
	if (ret)
		goto out;
	ret = ar0521_apply_flip_locked(sensor);
	if (ret)
		goto out;
	ret = ar0521_apply_test_pattern_locked(sensor,
					       sensor->test_pattern->cur.val);
	if (ret)
		goto out;
	ret = ar0521_set_geometry(sensor);
	if (ret)
		goto out;
	ar0521_update_exposure_range_locked(sensor, mode,
					    sensor->vblank->cur.val);
	ret = ar0521_apply_vblank_locked(sensor, sensor->vblank->cur.val);
	if (ret)
		goto out;
	ret = ar0521_apply_exposure_locked(sensor, mode,
					   sensor->exposure->cur.val);

out:
	{
		int hold_ret = ar0521_group_hold(sensor, false);

		if (!ret)
			ret = hold_ret;
	}
	return ret;
}

static int ar0521_exit_lp11_locked(struct ar0521 *sensor)
{
	int ret;

	/*
	 * power_on programs HISPI_TEST_MODE LP11 for PHY bring-up
	 * (4-lane readback 0x03C4). Clear the test-mode word before
	 * FS/FE so lanes leave LP11 test. RR: 0x3066 is lane/test.
	 */
	ret = ar0521_write_reg(sensor, AR0521_REG_HISPI_TEST_MODE, 0x0000);
	if (ret)
		return ret;

	/*
	 * RK DTS has no clock-noncontinuous; CSI expects a continuous
	 * clock. Keep other 0x31BC timing bits; set cont_tx_clk only
	 * (0x068C -> 0x868C).
	 */
	ret = ar0521_update_bits(sensor, AR0521_REG_HISPI_TIMING,
				 AR0521_REG_HISPI_TIMING_CONT_TX_CLK,
				 AR0521_REG_HISPI_TIMING_CONT_TX_CLK);
	if (ret)
		return ret;

	return ar0521_write_reg(sensor, AR0521_REG_HISPI_CONTROL_STATUS, 0);
}

static int ar0521_stream_on_bits(struct ar0521 *sensor)
{
	int ret;

	ret = ar0521_exit_lp11_locked(sensor);
	if (ret)
		return ret;

	/*
	 * Mainline AR0521 writes RESET_DEFAULTS|STREAM as a whole word
	 * rather than OR-ing STREAM onto whatever RESET currently holds.
	 * Leaving leftover RESET bits (INIT/RESTART/GROUP_HOLD) can keep
	 * MIPI in LP-11 / no FS-FE.
	 */
	ret = ar0521_write_reg(sensor, AR0521_REG_RESET,
			       AR0521_REG_RESET_DEFAULTS |
			       AR0521_REG_RESET_STREAM);
	if (ret)
		return ret;

	__v4l2_ctrl_grab(sensor->vflip, 1);
	__v4l2_ctrl_grab(sensor->hflip, 1);
	return 0;
}

static int ar0521_prepare_mode_stream_locked(struct ar0521 *sensor,
					      enum ar0521_op_mode mode)
{
	int ret;

	if (mode == AR0521_FREE_RUN)
		return ar0521_stream_on_bits(sensor);
	if (mode != AR0521_TRIGGER_ONE_SHOT)
		return -EINVAL;

	ret = ar0521_exit_lp11_locked(sensor);
	if (ret)
		return ret;
	if (ar0521_use_grr(sensor)) {
		ret = ar0521_stream_bit(sensor, true);
		if (ret)
			return ret;
	}
	__v4l2_ctrl_grab(sensor->vflip, 1);
	__v4l2_ctrl_grab(sensor->hflip, 1);
	return 0;
}

static int ar0521_stream_off_bits(struct ar0521 *sensor)
{
	int ret;

	ret = ar0521_stream_bit(sensor, false);
	if (ret)
		return ret;
	/* Leave Slave's frame-start wait only after requesting stream off. */
	if (sensor->slave_backup_valid) {
		ret = ar0521_update_bits(sensor, AR0521_REG_VD_TRIG_NEW_FRAME,
					 AR0521_SLAVE_VD_TRIG, 0);
		if (ret)
			return ret;
	}
	ret = ar0521_wait_standby_locked(sensor);
	if (ret)
		return ret;

	__v4l2_ctrl_grab(sensor->vflip, 0);
	__v4l2_ctrl_grab(sensor->hflip, 0);
	return 0;
}

static int ar0521_quick_stream(struct ar0521 *sensor, bool on)
{
	int ret;

	if (on && sensor->grr_faulted)
		return -EIO;
	if (!sensor->streaming || !pm_runtime_active(sensor->dev))
		return -EINVAL;

	if (on) {
		ret = ar0521_exit_lp11_locked(sensor);
		if (ret)
			return ret;
		if (sensor->active_mode == AR0521_TRIGGER_ONE_SHOT) {
			if (!ar0521_use_grr(sensor))
				return 0;
			ret = ar0521_update_bits(sensor, AR0521_REG_RESET,
						 AR0521_REG_RESET_GPI,
						 AR0521_REG_RESET_GPI);
			if (ret)
				return ret;
		}
		ret = ar0521_stream_bit(sensor, true);
		if (ret)
			return ret;
		if (sensor->active_mode == AR0521_FREE_RUN &&
		    sensor->light_source_enabled)
			ar0521_light_source_set_locked(sensor, true);
		return 0;
	}

	ar0521_light_source_set_locked(sensor, false);
	return ar0521_stream_bit(sensor, false);
}

/* IRQ callback: no sensor mutex, I2C, or sleep. */
static int ar0521_grr_frame_irq(struct v4l2_subdev *sd, u32 status,
			      bool *handled)
{
	struct ar0521 *sensor = to_ar0521(sd);
	unsigned long flags;
	int phase;

	*handled = false;
	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	phase = atomic_read(&sensor->grr_phase);
	if (phase == AR0521_GRR_IDLE)
		goto unlock;
	*handled = true;
	if (status == RK_CAMERA_FRAME_START &&
	    (atomic_read(&sensor->grr_release_requested) ||
	     atomic_read(&sensor->grr_released)) &&
	    atomic_cmpxchg(&sensor->grr_phase, AR0521_GRR_WAIT_START,
			   AR0521_GRR_WAIT_END) == AR0521_GRR_WAIT_START) {
		WRITE_ONCE(sensor->grr_start_ns, ktime_get_ns());
		complete(&sensor->grr_start);
		goto unlock;
	}
	if (status == RK_CAMERA_FRAME_END &&
	    atomic_cmpxchg(&sensor->grr_phase, AR0521_GRR_WAIT_END,
			   AR0521_GRR_DONE) == AR0521_GRR_WAIT_END) {
		WRITE_ONCE(sensor->grr_end_ns, ktime_get_ns());
		complete(&sensor->grr_end);
		if (!queue_work(sensor->grr_reclose_wq,
				&sensor->grr_reclose_work)) {
			WRITE_ONCE(sensor->grr_reclose_ret, -EBUSY);
			complete(&sensor->grr_reclose);
		}
		goto unlock;
	}
	atomic_set(&sensor->grr_phase, AR0521_GRR_ERROR);
	complete(&sensor->grr_start);
	complete(&sensor->grr_end);
unlock:
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);
	return 0;
}

static int ar0521_ers_frame_irq(struct v4l2_subdev *sd, u32 status,
			      bool *handled)
{
	struct ar0521 *sensor = to_ar0521(sd);
	unsigned long flags;
	bool queue_off = false;
	int phase;

	*handled = false;
	spin_lock_irqsave(&sensor->ers_irq_lock, flags);
	phase = atomic_read(&sensor->ers_phase);
	if (phase == AR0521_ERS_IDLE)
		goto unlock;
	*handled = true;
	if (status == RK_CAMERA_FRAME_START) {
		sensor->ers_fs_count++;
		if (phase == AR0521_ERS_WAIT_FS &&
		    sensor->ers_fs_count == 1) {
			WRITE_ONCE(sensor->ers_first_fs_ns, ktime_get_ns());
			atomic_set(&sensor->ers_phase, AR0521_ERS_WAIT_FE);
			complete(&sensor->ers_fs);
			queue_off = true;
		} else {
			sensor->ers_protocol_error = true;
		}
	} else if (status == RK_CAMERA_FRAME_END) {
		sensor->ers_fe_count++;
		if (phase == AR0521_ERS_WAIT_FE &&
		    sensor->ers_fe_count == 1) {
			WRITE_ONCE(sensor->ers_first_fe_ns, ktime_get_ns());
			atomic_set(&sensor->ers_phase,
				   AR0521_ERS_WAIT_STANDBY);
			complete(&sensor->ers_fe);
		} else {
			sensor->ers_protocol_error = true;
		}
	} else {
		sensor->ers_protocol_error = true;
		complete(&sensor->ers_fs);
		complete(&sensor->ers_fe);
	}
	if (queue_off && !queue_work(sensor->grr_reclose_wq,
				     &sensor->ers_stream_off_work)) {
		WRITE_ONCE(sensor->ers_off_ret, -EBUSY);
		complete(&sensor->ers_off);
	}
unlock:
	spin_unlock_irqrestore(&sensor->ers_irq_lock, flags);
	return 0;
}

static int ar0521_grr_frame_notify(struct notifier_block *nb,
				 unsigned long action, void *data)
{
	struct ar0521 *sensor = container_of(nb, struct ar0521, grr_frame_notifier);
	struct rk_camera_frame_event *event = data;
	bool handled;

	if (!event->terminal || event->terminal != sensor->sd.fwnode)
		return NOTIFY_DONE;
	ar0521_ers_frame_irq(&sensor->sd, event->mask, &handled);
	if (handled)
		return NOTIFY_OK;
	ar0521_grr_frame_irq(&sensor->sd, event->mask, &handled);
	return handled ? NOTIFY_OK : NOTIFY_DONE;
}

static int ar0521_grr_gate(struct ar0521 *sensor, u16 value)
{
	u16 actual = 0;
	int write_ret, read_ret = -EINPROGRESS, ret;

	mutex_lock(&sensor->grr_gate_lock);
	sensor->grr_gate_calls++;
	write_ret = ar0521_write_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME, value);
	if (!write_ret)
		read_ret = ar0521_read_reg(sensor, AR0521_REG_VD_TRIG_NEW_FRAME, &actual);
	ret = write_ret ? write_ret : read_ret;
	if (!ret && actual != value)
		ret = -EIO;
	if (ret && !sensor->grr_gate_fail_call) {
		sensor->grr_gate_fail_call = sensor->grr_gate_calls;
		sensor->grr_gate_target = value;
		sensor->grr_gate_actual = actual;
		sensor->grr_gate_write_ret = write_ret;
		sensor->grr_gate_read_ret = read_ret;
	}
	mutex_unlock(&sensor->grr_gate_lock);
	return ret;
}

/* Close after FRAME_END without depending on the sysfs caller's wakeup. */
static void ar0521_grr_reclose_work(struct work_struct *work)
{
	struct ar0521 *sensor = container_of(work, struct ar0521,
					     grr_reclose_work);
	int ret;

	ret = ar0521_grr_gate(sensor, AR0521_SLAVE_VD_TRIG);
	WRITE_ONCE(sensor->grr_reclose_ns, ktime_get_ns());
	WRITE_ONCE(sensor->grr_reclose_ret, ret);
	complete(&sensor->grr_reclose);
}

static void ar0521_ers_stream_off_work(struct work_struct *work)
{
	struct ar0521 *sensor = container_of(work, struct ar0521,
					     ers_stream_off_work);
	int ret;

	WRITE_ONCE(sensor->ers_off_request_ns, ktime_get_ns());
	ret = ar0521_stream_bit(sensor, false);
	WRITE_ONCE(sensor->ers_off_ret, ret);
	complete(&sensor->ers_off);
}

/* Use the rearm edge without host-side settling delays. Timing of the shortened
 * path still requires hardware validation across the full exposure range.
 */
static int ar0521_grr_trigger_locked(struct ar0521 *sensor)
{
	u16 gpio, gpio_select, rd_lo, rd_hi;
	u64 read_us;
	unsigned long start_timeout, end_timeout, flags;
	int ret, close_ret, phase;

	lockdep_assert_held(&sensor->mutex);
	if (!sensor->streaming || sensor->active_mode != AR0521_TRIGGER_ONE_SHOT ||
	    !ar0521_use_grr(sensor))
		return -EINVAL;
	if (sensor->grr_faulted)
		return -EIO;

	ret = ar0521_read_reg(sensor, AR0521_REG_GPIO_GPO_2, &gpio);
	if (ret)
		return ret;
	/* GPIO1 may report SHUTTER or the normal profile's constant low.
	 * Neither low level proves frame completion; START/END IRQs do that.
	 */
	gpio_select = (gpio >> 7) & 7;
	if ((gpio & BIT(1)) || (gpio_select != 1 && gpio_select != 2))
		return -EBUSY;
	ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_READ_START, &rd_lo);
	if (ret)
		return ret;
	ret = ar0521_read_reg(sensor, AR0521_REG_GLOBAL_READ_START_HI, &rd_hi);
	if (ret)
		return ret;
	read_us = DIV_ROUND_UP_ULL((((u64)(rd_hi & 0xff) << 16) | rd_lo) *
				  AR0521_GRR_SCALE * 1000000ULL,
				  AR0521_VT_PIX_CLK_HZ);
	start_timeout = usecs_to_jiffies(read_us + 250000);
	end_timeout = usecs_to_jiffies(DIV_ROUND_UP_ULL(
		(u64)sensor->format.height * ar0521_line_period_ns(sensor), 1000) + 100000);

	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	reinit_completion(&sensor->grr_start);
	reinit_completion(&sensor->grr_end);
	reinit_completion(&sensor->grr_reclose);
	atomic_set(&sensor->grr_released, 0);
	atomic_set(&sensor->grr_release_requested, 0);
	sensor->grr_pwm_call_ns = 0;
	sensor->grr_start_ns = 0;
	sensor->grr_end_ns = 0;
	sensor->grr_release_ns = 0;
	sensor->grr_release_request_ns = 0;
	sensor->grr_reclose_ns = 0;
	sensor->grr_reclose_ret = -EINPROGRESS;
	atomic_set(&sensor->grr_phase, AR0521_GRR_WAIT_START);
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);

	sensor->grr_gate_calls = 0;
	sensor->grr_gate_fail_call = 0;
	sensor->grr_gate_target = 0;
	sensor->grr_gate_actual = 0;
	sensor->grr_gate_write_ret = 0;
	sensor->grr_gate_read_ret = 0;
	ret = ar0521_grr_gate(sensor, AR0521_SLAVE_VD_TRIG);
	if (ret)
		goto out;
	ret = ar0521_update_bits(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER,
				 AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR, 0);
	if (ret)
		goto out;
	ret = ar0521_update_bits(sensor, AR0521_REG_GLOBAL_SEQ_TRIGGER,
				 AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR,
				 AR0521_REG_GLOBAL_SEQ_TRIGGER_GRR);
	if (ret)
		goto out;
	ret = ar0521_read_reg(sensor, AR0521_REG_GPIO_GPO_2, &gpio);
	if (ret)
		goto out;
	if ((gpio & BIT(1)) || ((gpio >> 7) & 7) != gpio_select ||
	    atomic_read(&sensor->grr_phase) != AR0521_GRR_WAIT_START) {
		ret = -EPROTO;
		goto out;
	}

	/* Direct-release diagnostic: illumination covers release and readout. */
	if (sensor->light_source_enabled && sensor->light_source_gpio) {
		ar0521_light_source_set_locked(sensor, true);
		ar0521_sleep_us(sensor->light_source_advance_us);
	}
	/* Publish intent before gate I2C so IRQs may stage START/END. This is a
	 * software request timestamp, not the physical edge; only a successful
	 * gate write/read below confirms grr_released.
	 */
	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	if (atomic_read(&sensor->grr_phase) != AR0521_GRR_WAIT_START) {
		ret = -EPROTO;
	} else {
		sensor->grr_release_request_ns = ktime_get_ns();
		atomic_set(&sensor->grr_release_requested, 1);
		ret = 0;
	}
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);
	if (ret)
		goto out;
	ret = ar0521_grr_gate(sensor, 0);
	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	if (!ret) {
		sensor->grr_release_ns = ktime_get_ns();
		phase = atomic_read(&sensor->grr_phase);
		if (phase == AR0521_GRR_WAIT_START ||
		    phase == AR0521_GRR_WAIT_END ||
		    phase == AR0521_GRR_DONE)
			atomic_set(&sensor->grr_released, 1);
		else
			ret = -EPROTO;
	}
	atomic_set(&sensor->grr_release_requested, 0);
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);
	if (ret)
		goto out;
	if (!wait_for_completion_timeout(&sensor->grr_start, start_timeout)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	phase = atomic_read(&sensor->grr_phase);
	if (phase != AR0521_GRR_WAIT_END && phase != AR0521_GRR_DONE) {
		ret = -EPROTO;
		goto out;
	}
	/* Keep Slave disabled through readout; following ERS is not qualified. */
	if (!wait_for_completion_timeout(&sensor->grr_end, end_timeout)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	if (atomic_read(&sensor->grr_phase) != AR0521_GRR_DONE) {
		ret = -EPROTO;
		goto out;
	}
	if (!wait_for_completion_timeout(&sensor->grr_reclose,
					 usecs_to_jiffies(8000))) {
		ret = -ETIME;
		goto out;
	}
	ret = READ_ONCE(sensor->grr_reclose_ret);
	if (ret)
		goto out;
	if (READ_ONCE(sensor->grr_reclose_ns) -
	    READ_ONCE(sensor->grr_end_ns) > 8000000)
		ret = -ETIME;

out:
	/* Preserve an ERROR seen before out, then fence new work before draining. */
	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	if (!ret && atomic_read(&sensor->grr_phase) != AR0521_GRR_DONE)
		ret = -EPROTO;
	atomic_set(&sensor->grr_phase, AR0521_GRR_CLOSING);
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);
	flush_work(&sensor->grr_reclose_work);
	close_ret = ar0521_grr_gate(sensor, AR0521_SLAVE_VD_TRIG);
	if (!ret)
		ret = close_ret;
	spin_lock_irqsave(&sensor->grr_irq_lock, flags);
	if (!ret && atomic_read(&sensor->grr_phase) != AR0521_GRR_CLOSING)
		ret = -EPROTO;
	atomic_set(&sensor->grr_release_requested, 0);
	atomic_set(&sensor->grr_phase, AR0521_GRR_IDLE);
	spin_unlock_irqrestore(&sensor->grr_irq_lock, flags);
	if (ret) {
		sensor->grr_faulted = true;
		/* Keep the existing fault recovery: force PWM idle, then standby. */
		close_ret = ar0521_init_trigger_pwm(sensor);
		if (close_ret)
			dev_err(sensor->dev, "GRR failure: PWM idle failed (%d)\n", close_ret);
		close_ret = ar0521_stream_bit(sensor, false);
		if (close_ret)
			dev_err(sensor->dev, "GRR failure: standby failed (%d)\n", close_ret);
	}
	if (sensor->light_source_enabled && sensor->light_source_gpio) {
		ar0521_sleep_us(sensor->light_source_off_delay_us);
		ar0521_light_source_set_locked(sensor, false);
	}
	sensor->grr_last_ret = ret;
	return ret;
}

static int ar0521_ers_trigger_locked(struct ar0521 *sensor)
{
	u16 status, reset;
	u64 frame_us, exposure_us;
	unsigned long fs_timeout, fe_timeout, flags;
	bool light_on = false;
	bool late_cleanup = false;
	int ret, off_ret, close_ret = 0;

	lockdep_assert_held(&sensor->mutex);
	if (!sensor->streaming || sensor->active_mode != AR0521_TRIGGER_ONE_SHOT ||
	    ar0521_use_grr(sensor))
		return -EINVAL;
	if (sensor->grr_faulted)
		return -EIO;
	if (sensor->slave_backup_valid)
		return -EBUSY;

	ret = ar0521_read_reg(sensor, AR0521_REG_FRAME_STATUS, &status);
	if (ret)
		return ret;
	if (!(status & AR0521_REG_FRAME_STATUS_STANDBY))
		return -EBUSY;
	ret = ar0521_read_reg(sensor, AR0521_REG_RESET, &reset);
	if (ret)
		return ret;
	if (reset & AR0521_REG_RESET_STREAM)
		return -EBUSY;

	ret = ar0521_read_timing_locked(sensor, &frame_us, &exposure_us);
	if (ret)
		return ret;
	fs_timeout = usecs_to_jiffies(frame_us + 100000ULL);
	fe_timeout = usecs_to_jiffies(frame_us + max_t(u64, frame_us,
						       exposure_us) + 100000ULL);

	spin_lock_irqsave(&sensor->ers_irq_lock, flags);
	reinit_completion(&sensor->ers_fs);
	reinit_completion(&sensor->ers_fe);
	reinit_completion(&sensor->ers_off);
	sensor->ers_protocol_error = false;
	sensor->ers_off_ret = -EINPROGRESS;
	sensor->ers_cleanup_ret = 0;
	sensor->ers_fs_count = 0;
	sensor->ers_fe_count = 0;
	sensor->ers_stream_on_ns = 0;
	sensor->ers_first_fs_ns = 0;
	sensor->ers_off_request_ns = 0;
	sensor->ers_first_fe_ns = 0;
	sensor->ers_standby_ns = 0;
	atomic_set(&sensor->ers_phase, AR0521_ERS_WAIT_FS);
	spin_unlock_irqrestore(&sensor->ers_irq_lock, flags);

	if (sensor->light_source_enabled && sensor->light_source_gpio) {
		ar0521_light_source_set_locked(sensor, true);
		light_on = true;
		ar0521_sleep_us(sensor->light_source_advance_us);
	}

	WRITE_ONCE(sensor->ers_stream_on_ns, ktime_get_ns());
	ret = ar0521_stream_bit(sensor, true);
	if (ret)
		goto out;
	if (!wait_for_completion_timeout(&sensor->ers_fs, fs_timeout)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	if (READ_ONCE(sensor->ers_protocol_error)) {
		ret = -EPROTO;
		goto out;
	}
	if (!wait_for_completion_timeout(&sensor->ers_off, fs_timeout)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	off_ret = READ_ONCE(sensor->ers_off_ret);
	if (off_ret) {
		ret = off_ret;
		goto out;
	}
	if (READ_ONCE(sensor->ers_protocol_error)) {
		ret = -EPROTO;
		goto out;
	}
	if (!wait_for_completion_timeout(&sensor->ers_fe, fe_timeout)) {
		ret = -ETIMEDOUT;
		goto out;
	}
	if (READ_ONCE(sensor->ers_protocol_error)) {
		ret = -EPROTO;
		goto out;
	}
	ret = ar0521_wait_standby_locked(sensor);
	if (ret)
		goto out;
	WRITE_ONCE(sensor->ers_standby_ns, ktime_get_ns());

out:
	spin_lock_irqsave(&sensor->ers_irq_lock, flags);
	if (!ret && (READ_ONCE(sensor->ers_protocol_error) ||
		     sensor->ers_fs_count != 1 || sensor->ers_fe_count != 1))
		ret = -EPROTO;
	atomic_set(&sensor->ers_phase, AR0521_ERS_CLOSING);
	spin_unlock_irqrestore(&sensor->ers_irq_lock, flags);
	flush_work(&sensor->ers_stream_off_work);
	spin_lock_irqsave(&sensor->ers_irq_lock, flags);
	if (!ret && (READ_ONCE(sensor->ers_protocol_error) ||
		     sensor->ers_fs_count != 1 || sensor->ers_fe_count != 1))
		ret = -EPROTO;
	spin_unlock_irqrestore(&sensor->ers_irq_lock, flags);
	if (ret) {
		close_ret = ar0521_stream_bit(sensor, false);
		if (!close_ret)
			close_ret = ar0521_wait_standby_locked(sensor);
		sensor->ers_cleanup_ret = close_ret;
	}
	spin_lock_irqsave(&sensor->ers_irq_lock, flags);
	if (!ret && (READ_ONCE(sensor->ers_protocol_error) ||
		     sensor->ers_fs_count != 1 || sensor->ers_fe_count != 1)) {
		ret = -EPROTO;
		late_cleanup = true;
	}
	atomic_set(&sensor->ers_phase, AR0521_ERS_IDLE);
	spin_unlock_irqrestore(&sensor->ers_irq_lock, flags);
	if (late_cleanup) {
		close_ret = ar0521_stream_bit(sensor, false);
		if (!close_ret)
			close_ret = ar0521_wait_standby_locked(sensor);
		sensor->ers_cleanup_ret = close_ret;
	}
	if (ret)
		sensor->grr_faulted = true;
	if (light_on) {
		ar0521_sleep_us(sensor->light_source_off_delay_us);
		ar0521_light_source_set_locked(sensor, false);
	}
	sensor->ers_last_ret = ret;
	return ret;
}

static int ar0521_set_ctrl(struct v4l2_ctrl *ctrl);
static int ar0521_get_volatile_ctrl(struct v4l2_ctrl *ctrl);
static int ar0521_set_trigger_shutter_mode_locked(
	struct ar0521 *sensor, enum ar0521_trigger_shutter_mode mode,
	bool allow_live_restart);
static int ar0521_mode_switch(struct ar0521 *sensor, enum ar0521_op_mode new_mode);

static const struct v4l2_ctrl_ops ar0521_ctrl_ops = {
	.s_ctrl = ar0521_set_ctrl,
	.g_volatile_ctrl = ar0521_get_volatile_ctrl,
};

static const struct v4l2_ctrl_config ar0521_trigger_shutter_mode_ctrl_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_TRIGGER_SHUTTER_MODE,
	.type = V4L2_CTRL_TYPE_MENU,
	.name = "Trigger Shutter Mode",
	.min = AR0521_TRIGGER_ERS,
	.max = AR0521_TRIGGER_GRR,
	.def = AR0521_TRIGGER_GRR,
	.qmenu = ar0521_trigger_shutter_mode_menu,
	.flags = V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
};

static const struct v4l2_ctrl_config ar0521_op_mode_ctrl_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_OP_MODE,
	.type = V4L2_CTRL_TYPE_MENU,
	.name = "Trigger Mode",
	.min = AR0521_FREE_RUN,
	.max = AR0521_TRIGGER_ONE_SHOT,
	.def = AR0521_FREE_RUN,
	.qmenu = ar0521_op_mode_menu,
};

static const struct v4l2_ctrl_config ar0521_light_source_enable_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_LIGHT_SOURCE_ENABLE,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.name = "light_source_enable",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config ar0521_light_source_active_level_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_LIGHT_SOURCE_ACTIVE_LEVEL,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.name = "light_source_active_level",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config ar0521_light_source_advance_us_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_LIGHT_SOURCE_ADVANCE_US,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "light_source_advance_us",
	.min = 0,
	.max = 100000,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config ar0521_light_source_off_delay_us_cfg = {
	.ops = &ar0521_ctrl_ops,
	.id = V4L2_CID_AR0521_LIGHT_SOURCE_OFF_DELAY_US,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "light_source_off_delay_us",
	.min = 0,
	.max = 1000000,
	.step = 1,
	.def = 0,
};

static ssize_t run_mode_show(struct device *dev,
			     struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf,
			 "pending=%s\nactive=%s\nstreaming=%u\navailable=free_run master_fast_trigger\n",
			 ar0521_op_mode_name(sensor->pending_mode),
			 ar0521_op_mode_name(sensor->active_mode),
			 sensor->streaming);
	mutex_unlock(&sensor->mutex);

	return len;
}

static ssize_t run_mode_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	enum ar0521_op_mode mode;
	int ret;

	if (!sensor || !sensor->op_mode_ctrl)
		return -ENODEV;

	ret = ar0521_parse_run_mode(buf, &mode);
	if (ret)
		return ret;

	ret = v4l2_ctrl_s_ctrl(sensor->op_mode_ctrl, mode);
	if (ret)
		return ret;

	mutex_lock(&sensor->mutex);
	if (sensor->pending_mode != mode)
		dev_warn(dev,
			 "run mode request=%s but state is pending=%s active=%s streaming=%u\n",
			 ar0521_op_mode_name(mode),
			 ar0521_op_mode_name(sensor->pending_mode),
			 ar0521_op_mode_name(sensor->active_mode),
			 sensor->streaming);
	else
		dev_info(dev,
			 "run mode request=%s pending=%s active=%s streaming=%u\n",
			 ar0521_op_mode_name(mode),
			 ar0521_op_mode_name(sensor->pending_mode),
			 ar0521_op_mode_name(sensor->active_mode),
			 sensor->streaming);
	mutex_unlock(&sensor->mutex);

	return count;
}

static DEVICE_ATTR_RW(run_mode);

static ssize_t trigger_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf,
			 "available=echo 1 > trigger\npulse_us=%u\nidle=low\nactive=high\npwm_present=%u\npending=%s\nactive_mode=%s\nstreaming=%u\n",
			 sensor->trigger_pulse_us,
			 !!sensor->trigger_pwm,
			 ar0521_op_mode_name(sensor->pending_mode),
			 ar0521_op_mode_name(sensor->active_mode),
			 sensor->streaming);
	mutex_unlock(&sensor->mutex);

	return len;
}

static ssize_t trigger_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	unsigned int val;
	int ret;

	if (!sensor)
		return -ENODEV;

	if (kstrtouint(buf, 0, &val)) {
		mutex_lock(&sensor->mutex);
		if (ar0521_use_grr(sensor))
			sensor->grr_last_ret = -EINVAL;
		else
			sensor->ers_last_ret = -EINVAL;
		mutex_unlock(&sensor->mutex);
		return -EINVAL;
	}
	if (!val)
		return count;
	if (val != 1) {
		mutex_lock(&sensor->mutex);
		if (ar0521_use_grr(sensor))
			sensor->grr_last_ret = -EINVAL;
		else
			sensor->ers_last_ret = -EINVAL;
		mutex_unlock(&sensor->mutex);
		return -EINVAL;
	}

	mutex_lock(&sensor->mutex);
	if (sensor->grr_faulted) {
		ret = -EIO;
	} else if (ar0521_use_grr(sensor)) {
		ret = ar0521_grr_trigger_locked(sensor);
		sensor->grr_last_ret = ret;
	} else {
		ret = ar0521_ers_trigger_locked(sensor);
		sensor->ers_last_ret = ret;
	}
	mutex_unlock(&sensor->mutex);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(trigger);

static ssize_t trigger_pulse_us_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "%u\n", sensor->trigger_pulse_us);
	mutex_unlock(&sensor->mutex);

	return len;
}

static ssize_t trigger_pulse_us_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	unsigned int pulse_us;

	if (!sensor)
		return -ENODEV;

	if (kstrtouint(buf, 0, &pulse_us))
		return -EINVAL;
	if (pulse_us < AR0521_TRIGGER_PULSE_US_MIN ||
	    pulse_us > AR0521_TRIGGER_PULSE_US_MAX)
		return -ERANGE;

	mutex_lock(&sensor->mutex);
	sensor->trigger_pulse_us = pulse_us;
	mutex_unlock(&sensor->mutex);

	dev_info(dev, "trigger pulse width set to %u us\n", pulse_us);
	return count;
}

static DEVICE_ATTR_RW(trigger_pulse_us);

static int ar0521_set_trigger_shutter_mode_locked(
	struct ar0521 *sensor, enum ar0521_trigger_shutter_mode mode,
	bool allow_live_restart);

/* Switch while stopped: reconnecting a high GPI input can emit a frame. */
static ssize_t grr_rearm_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "%u\n", sensor->grr_rearm);
	mutex_unlock(&sensor->mutex);
	return len;
}

static ssize_t grr_rearm_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	bool enable;
	int ret = kstrtobool(buf, &enable);

	if (ret)
		return ret;
	mutex_lock(&sensor->mutex);
	ret = ar0521_set_trigger_shutter_mode_locked(sensor,
		enable ? AR0521_TRIGGER_GRR : AR0521_TRIGGER_ERS, false);
	mutex_unlock(&sensor->mutex);
	return ret ? ret : count;
}

static DEVICE_ATTR_RW(grr_rearm);

static ssize_t grr_last_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf,
		"ret=%d faulted=%u pwm_call_ns=%llu release_request_ns=%llu release_ns=%llu start_ns=%llu reclose_ns=%llu end_ns=%llu gate_calls=%u gate_fail_call=%u gate_target=0x%04x gate_actual=0x%04x gate_write_ret=%d gate_read_ret=%d\n",
		sensor->grr_last_ret, sensor->grr_faulted, sensor->grr_pwm_call_ns,
		sensor->grr_release_request_ns, sensor->grr_release_ns, sensor->grr_start_ns,
		sensor->grr_reclose_ns, sensor->grr_end_ns,
		sensor->grr_gate_calls, sensor->grr_gate_fail_call,
		sensor->grr_gate_target, sensor->grr_gate_actual,
		sensor->grr_gate_write_ret, sensor->grr_gate_read_ret);
	mutex_unlock(&sensor->mutex);
	return len;
}

static DEVICE_ATTR_RO(grr_last);

static ssize_t ers_last_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf,
		"ret=%d faulted=%u stream_on_ns=%llu first_fs_ns=%llu off_request_ns=%llu first_fe_ns=%llu standby_ns=%llu fs_count=%u fe_count=%u protocol_error=%u off_ret=%d cleanup_ret=%d\n",
		sensor->ers_last_ret, sensor->grr_faulted,
		sensor->ers_stream_on_ns, sensor->ers_first_fs_ns,
		sensor->ers_off_request_ns, sensor->ers_first_fe_ns,
		sensor->ers_standby_ns, sensor->ers_fs_count,
		sensor->ers_fe_count, sensor->ers_protocol_error,
		sensor->ers_off_ret, sensor->ers_cleanup_ret);
	mutex_unlock(&sensor->mutex);
	return len;
}

static DEVICE_ATTR_RO(ers_last);

static ssize_t hdr_mode_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "%u\n", sensor->hdr_mode);
	mutex_unlock(&sensor->mutex);
	return len;
}

static ssize_t hdr_mode_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	unsigned int val;
	int ret = 0;

	if (!sensor)
		return -ENODEV;
	if (kstrtouint(buf, 0, &val) || val > 2)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	if (sensor->streaming)
		ret = -EBUSY;
	else
		sensor->hdr_mode = (u8)val;
	mutex_unlock(&sensor->mutex);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(hdr_mode);

static ssize_t hdr_vc_swap_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "%u\n", sensor->hdr_vc_swap);
	mutex_unlock(&sensor->mutex);
	return len;
}

static ssize_t hdr_vc_swap_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	unsigned int val;
	int ret = 0;

	if (!sensor)
		return -ENODEV;
	if (kstrtouint(buf, 0, &val) || val > 1)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	if (sensor->streaming)
		ret = -EBUSY;
	else
		sensor->hdr_vc_swap = (u8)val;
	mutex_unlock(&sensor->mutex);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(hdr_vc_swap);

static ssize_t hdr_ratio_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "%u\n", sensor->hdr_ratio);
	mutex_unlock(&sensor->mutex);
	return len;
}

static int ar0521_set_hdr_ratio_locked(struct ar0521 *sensor, u32 ratio)
{
	u32 old_ratio = sensor->hdr_ratio;
	int ret, rollback, release;

	if (!sensor->streaming || !sensor->hdr_mode) {
		sensor->hdr_ratio = ratio;
		return 0;
	}

	if (!pm_runtime_active(sensor->dev))
		return -EIO;
	ret = ar0521_group_hold(sensor, true);
	if (ret)
		return ret;
	sensor->hdr_ratio = ratio;
	ret = ar0521_apply_exposure_locked(sensor, sensor->active_mode,
					   sensor->exposure->cur.val);
	if (!ret)
		ret = ar0521_group_hold(sensor, false);
	if (!ret)
		return 0;

	/* Restore the entire timing tuple before releasing a partial update. */
	sensor->hdr_ratio = old_ratio;
	rollback = ar0521_apply_exposure_locked(sensor, sensor->active_mode,
						sensor->exposure->cur.val);
	release = ar0521_group_hold(sensor, false);
	if (rollback || release) {
		sensor->grr_faulted = true;
		dev_err(sensor->dev, "HDR ratio rollback failed (%d, %d)\n",
			rollback, release);
	}
	return ret;
}

static ssize_t hdr_ratio_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	unsigned int val;
	int ret;

	if (!sensor)
		return -ENODEV;
	if (kstrtouint(buf, 0, &val) || val < 2 || val > 64)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	ret = ar0521_set_hdr_ratio_locked(sensor, val);
	mutex_unlock(&sensor->mutex);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(hdr_ratio);

static ssize_t hdr_mipi_ctrl2_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	ssize_t len;

	if (!sensor)
		return -ENODEV;

	mutex_lock(&sensor->mutex);
	len = sysfs_emit(buf, "0x%04x\n", sensor->hdr_mipi_ctrl2);
	mutex_unlock(&sensor->mutex);
	return len;
}

static ssize_t hdr_mipi_ctrl2_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct ar0521 *sensor = ar0521_from_dev(dev);
	u16 val;
	int ret = 0;

	if (!sensor)
		return -ENODEV;
	if (kstrtou16(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	if (sensor->streaming)
		ret = -EBUSY;
	else
		sensor->hdr_mipi_ctrl2 = val;
	mutex_unlock(&sensor->mutex);

	return ret ? ret : count;
}

static DEVICE_ATTR_RW(hdr_mipi_ctrl2);

static struct attribute *ar0521_attrs[] = {
	&dev_attr_grr_rearm.attr,
	&dev_attr_grr_last.attr,
	&dev_attr_ers_last.attr,
	&dev_attr_run_mode.attr,
	&dev_attr_trigger.attr,
	&dev_attr_trigger_pulse_us.attr,
	&dev_attr_hdr_mode.attr,
	&dev_attr_hdr_vc_swap.attr,
	&dev_attr_hdr_ratio.attr,
	&dev_attr_hdr_mipi_ctrl2.attr,
	NULL
};

static const struct attribute_group ar0521_attr_group = {
	.attrs = ar0521_attrs,
};

static int ar0521_ctrls_init(struct ar0521 *sensor)
{
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl_handler *handler = &sensor->ctrls;
	u32 def_exposure_us;
	int ret;

	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret < 0)
		return ret;

	ret = v4l2_ctrl_handler_init(handler, 24);
	if (ret)
		return ret;

	handler->lock = &sensor->mutex;

	def_exposure_us = ar0521_lines_to_exposure_us(sensor, 360);
	sensor->exposure = v4l2_ctrl_new_std(handler, &ar0521_ctrl_ops,
					     V4L2_CID_EXPOSURE, 1,
					     AR0521_TRIGGER_EXPOSURE_US_MAX, 1,
					     def_exposure_us);
	sensor->anal_gain = v4l2_ctrl_new_std(handler, &ar0521_ctrl_ops,
					      V4L2_CID_ANALOGUE_GAIN,
					      AR0521_ANA_GAIN_MIN,
					      AR0521_ANA_GAIN_MAX,
					      AR0521_ANA_GAIN_STEP,
					      AR0521_ANA_GAIN_DEFAULT);

	sensor->hflip = v4l2_ctrl_new_std(handler, &ar0521_ctrl_ops,
					  V4L2_CID_HFLIP, 0, 1, 1, 0);
	if (sensor->hflip)
		sensor->hflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	sensor->vflip = v4l2_ctrl_new_std(handler, &ar0521_ctrl_ops,
					  V4L2_CID_VFLIP, 0, 1, 1, 0);
	if (sensor->vflip)
		sensor->vflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	ar0521_setup_hblank(sensor, AR0521_WIDTH_MAX);

	sensor->vblank = v4l2_ctrl_new_std(
		handler, &ar0521_ctrl_ops, V4L2_CID_VBLANK,
		AR0521_HEIGHT_BLANKING_MIN,
		ar0521_align_vblank_even(AR0521_TOTAL_HEIGHT_MAX -
					 AR0521_HEIGHT_MAX),
		2, AR0521_HEIGHT_BLANKING_DEFAULT);

	sensor->link_freq = v4l2_ctrl_new_int_menu(handler, NULL,
						   V4L2_CID_LINK_FREQ,
						   ARRAY_SIZE(ar0521_link_freq_menu) - 1,
						   0, ar0521_link_freq_menu);
	if (sensor->link_freq)
		sensor->link_freq->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->pixel_rate = v4l2_ctrl_new_std(handler, NULL,
					       V4L2_CID_PIXEL_RATE,
					       AR0521_PIXEL_RATE_MIN,
					       AR0521_PIXEL_RATE_MAX, 1,
					       AR0521_PIXEL_RATE);
	if (sensor->pixel_rate)
		sensor->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	sensor->test_pattern =
		v4l2_ctrl_new_std_menu_items(handler, &ar0521_ctrl_ops,
					     V4L2_CID_TEST_PATTERN,
					     ARRAY_SIZE(ar0521_test_pattern_menu) - 1,
					     0, 0, ar0521_test_pattern_menu);
	sensor->op_mode_ctrl = v4l2_ctrl_new_custom(handler,
						    &ar0521_op_mode_ctrl_cfg,
						    NULL);
	v4l2_ctrl_new_custom(handler,
				     &ar0521_trigger_shutter_mode_ctrl_cfg, NULL);
	sensor->light_source_enable_ctrl =
		v4l2_ctrl_new_custom(handler, &ar0521_light_source_enable_cfg,
				     NULL);
	sensor->light_source_active_level_ctrl =
		v4l2_ctrl_new_custom(handler,
				     &ar0521_light_source_active_level_cfg, NULL);
	sensor->light_source_advance_us_ctrl =
		v4l2_ctrl_new_custom(handler, &ar0521_light_source_advance_us_cfg,
				     NULL);
	sensor->light_source_off_delay_us_ctrl =
		v4l2_ctrl_new_custom(handler,
				     &ar0521_light_source_off_delay_us_cfg, NULL);

	v4l2_ctrl_new_fwnode_properties(handler, &ar0521_ctrl_ops, &props);

	if (handler->error) {
		ret = handler->error;
		dev_err(sensor->dev, "failed to add controls (%d)\n", ret);
		v4l2_ctrl_handler_free(handler);
		return ret;
	}

	if (sensor->op_mode_ctrl) {
		mutex_lock(&sensor->mutex);
		ret = __v4l2_ctrl_s_ctrl(sensor->op_mode_ctrl,
					 sensor->pending_mode);
		mutex_unlock(&sensor->mutex);
		if (ret < 0) {
			dev_err(sensor->dev,
				"failed to sync default run mode control (%d)\n",
				ret);
			v4l2_ctrl_handler_free(handler);
			return ret;
		}
	}

	sensor->sd.ctrl_handler = handler;
	ar0521_update_exposure_range_locked(sensor, sensor->pending_mode,
					    sensor->vblank->cur.val);
	ar0521_update_ctrl_visibility_locked(sensor, sensor->pending_mode);
	return 0;
}

#define REGS_ENTRY(a)	{(a), ARRAY_SIZE(a)}
#define REGS(...)	REGS_ENTRY(((const __be16[]){__VA_ARGS__}))

static const struct initial_reg {
	const __be16 *data; /* data[0] is register address */
	unsigned int count;
} initial_regs[] = {
	REGS(be(0x0112), be(0x0C0C)), /* RAW12/RAW12; ADC 12-bit via 0x3F3E */

	/* 12-bit pedestal = 0xA8 (168 in 12-bit, matching 0x2A in 10-bit) */
	REGS(be(0x301E), be(0x00A8)),

	/* corrections_recommended_bayer */
	REGS(be(0x3042),
	     be(0x0004),  /* 3042: RNC: enable b/w rnc mode */
	     be(0x4580)), /* 3044: RNC: enable row noise correction */

	REGS(be(0x30D2),
	     be(0x0000),  /* 30D2: CRM/CC: enable crm on Visible and CC rows */
	     be(0x0000),  /* 30D4: CC: CC enabled with 16 samples per column */
	     /* 30D6: CC: bw mode enabled/12 bit data resolution/bw mode */
	     be(0x2FFF)),

	REGS(be(0x30DA),
	     be(0x0FFF),  /* 30DA: CC: column correction clip level 2 is 0 */
	     be(0x0FFF),  /* 30DC: CC: column correction clip level 3 is 0 */
	     be(0x0000)), /* 30DE: CC: Group FPN correction */

	/* RNC: rnc scaling factor = * 54 / 64 (32 / 38 * 64 = 53.9) */
	REGS(be(0x30EE), be(0x1136)),
	REGS(be(0x30FA), be(0xFD00)), /* GPIO0 = flash, GPIO1 = constant low */
	REGS(be(0x3120), be(0x0001)), /* dither disabled for 12bit mode */
	REGS(be(0x3172), be(0x0206)), /* txlo clk divider options */
	/* FDOC:fdoc settings with fdoc every frame turned of */
	REGS(be(0x3180), be(0x9434)),

	REGS(be(0x31B0),
	     be(0x008B),  /* 31B0: frame_preamble - FIXME check WRT lanes# */
	     be(0x0050)), /* 31B2: line_preamble - FIXME check WRT lanes# */

	/* don't use continuous clock mode while shut down */
	REGS(be(0x31BC), be(0x068C)),
	REGS(be(0x31E0), be(0x0781)), /* Fuse/2DDC: enable 2ddc */

	/* analog_setup_recommended_10bit */
	REGS(be(0x341A), be(0x4735)), /* Samp&Hold pulse in ADC */
	REGS(be(0x3420), be(0x4735)), /* Samp&Hold pulse in ADC */
	REGS(be(0x3426), be(0x8A1A)), /* ADC offset distribution pulse */
	REGS(be(0x342A), be(0x0018)), /* pulse_config */

	/* pixel_timing_recommended */
	REGS(be(0x3D00),
	     /* 3D00 */ be(0x043E), be(0x4760), be(0xFFFF), be(0xFFFF),
	     /* 3D08 */ be(0x8000), be(0x0510), be(0xAF08), be(0x0252),
	     /* 3D10 */ be(0x486F), be(0x5D5D), be(0x8056), be(0x8313),
	     /* 3D18 */ be(0x0087), be(0x6A48), be(0x6982), be(0x0280),
	     /* 3D20 */ be(0x8359), be(0x8D02), be(0x8020), be(0x4882),
	     /* 3D28 */ be(0x4269), be(0x6A95), be(0x5988), be(0x5A83),
	     /* 3D30 */ be(0x5885), be(0x6280), be(0x6289), be(0x6097),
	     /* 3D38 */ be(0x5782), be(0x605C), be(0xBF18), be(0x0961),
	     /* 3D40 */ be(0x5080), be(0x2090), be(0x4390), be(0x4382),
	     /* 3D48 */ be(0x5F8A), be(0x5D5D), be(0x9C63), be(0x8063),
	     /* 3D50 */ be(0xA960), be(0x9757), be(0x8260), be(0x5CFF),
	     /* 3D58 */ be(0xBF10), be(0x1681), be(0x0802), be(0x8000),
	     /* 3D60 */ be(0x141C), be(0x6000), be(0x6022), be(0x4D80),
	     /* 3D68 */ be(0x5C97), be(0x6A69), be(0xAC6F), be(0x4645),
	     /* 3D70 */ be(0x4400), be(0x0513), be(0x8069), be(0x6AC6),
	     /* 3D78 */ be(0x5F95), be(0x5F70), be(0x8040), be(0x4A81),
	     /* 3D80 */ be(0x0300), be(0xE703), be(0x0088), be(0x4A83),
	     /* 3D88 */ be(0x40FF), be(0xFFFF), be(0xFD70), be(0x8040),
	     /* 3D90 */ be(0x4A85), be(0x4FA8), be(0x4F8C), be(0x0070),
	     /* 3D98 */ be(0xBE47), be(0x8847), be(0xBC78), be(0x6B89),
	     /* 3DA0 */ be(0x6A80), be(0x6986), be(0x6B8E), be(0x6B80),
	     /* 3DA8 */ be(0x6980), be(0x6A88), be(0x7C9F), be(0x866B),
	     /* 3DB0 */ be(0x8765), be(0x46FF), be(0xE365), be(0xA679),
	     /* 3DB8 */ be(0x4A40), be(0x4580), be(0x44BC), be(0x7000),
	     /* 3DC0 */ be(0x8040), be(0x0802), be(0x10EF), be(0x0104),
	     /* 3DC8 */ be(0x3860), be(0x5D5D), be(0x5682), be(0x1300),
	     /* 3DD0 */ be(0x8648), be(0x8202), be(0x8082), be(0x598A),
	     /* 3DD8 */ be(0x0280), be(0x2048), be(0x3060), be(0x8042),
	     /* 3DE0 */ be(0x9259), be(0x865A), be(0x8258), be(0x8562),
	     /* 3DE8 */ be(0x8062), be(0x8560), be(0x9257), be(0x8221),
	     /* 3DF0 */ be(0x10FF), be(0xB757), be(0x9361), be(0x1019),
	     /* 3DF8 */ be(0x8020), be(0x9043), be(0x8E43), be(0x845F),
	     /* 3E00 */ be(0x835D), be(0x805D), be(0x8163), be(0x8063),
	     /* 3E08 */ be(0xA060), be(0x9157), be(0x8260), be(0x5CFF),
	     /* 3E10 */ be(0xFFFF), be(0xFFE5), be(0x1016), be(0x2048),
	     /* 3E18 */ be(0x0802), be(0x1C60), be(0x0014), be(0x0060),
	     /* 3E20 */ be(0x2205), be(0x8120), be(0x908F), be(0x6A80),
	     /* 3E28 */ be(0x6982), be(0x5F9F), be(0x6F46), be(0x4544),
	     /* 3E30 */ be(0x0005), be(0x8013), be(0x8069), be(0x6A80),
	     /* 3E38 */ be(0x7000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E40 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E48 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E50 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E58 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E60 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E68 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E70 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E78 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E80 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E88 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E90 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3E98 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3EA0 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3EA8 */ be(0x0000), be(0x0000), be(0x0000), be(0x0000),
	     /* 3EB0 */ be(0x0000), be(0x0000), be(0x0000)),

	REGS(be(0x3EB6), be(0x004C)), /* ECL */

	REGS(be(0x3EBA),
	     be(0xAAAD),  /* 3EBA */
	     be(0x0086)), /* 3EBC: Bias currents for FSC/ECL */

	REGS(be(0x3EC0),
	     be(0x1E00),  /* 3EC0: SFbin/SH mode settings */
	     be(0x100B),  /* 3EC2: CLK divider for ramp for 12 bit 400MHz */
	     /* 3EC4: FSC clamps for HDR mode and adc comp power down co */
	     be(0x3300),
	     be(0xEA44),  /* 3EC6: VLN and clk gating controls */
	     be(0x6F6F),  /* 3EC8: Txl0 and Txlo1 settings for normal mode */
	     be(0x2F4A),  /* 3ECA: CDAC/Txlo2/RSTGHI/RSTGLO settings */
	     be(0x0506),  /* 3ECC: RSTDHI/RSTDLO/CDAC/TXHI settings */
	     /* 3ECE: Ramp buffer settings and Booster enable (bits 0-5) */
	     be(0x203B),
	     be(0x13F0),  /* 3ED0: TXLO from atest/sf bin settings */
	     be(0xA53D),  /* 3ED2: Ramp offset */
	     be(0x862F),  /* 3ED4: TXLO open loop/row driver settings */
	     be(0x4081),  /* 3ED6: Txlatch fr cfpn rows/vln bias */
	     be(0x4003),  /* 3ED8: Ramp step setting for 12 bit 400 MHz */
	     be(0xA580),  /* 3EDA: Ramp Offset */
	     be(0xC000),  /* 3EDC: over range for rst and under range for sig */
	     be(0xC103)), /* 3EDE: over range for sig and col dec clk settings */

	/* corrections_recommended_bayer */
	REGS(be(0x3F00),
	     be(0x0017),  /* 3F00: BM_T0 */
	     be(0x02DD),  /* 3F02: BM_T1 */
	     /* 3F04: if Ana_gain less than 2, use noise_floor0, multipl */
	     be(0x0020),
	     /* 3F06: if Ana_gain between 4 and 7, use noise_floor2 and */
	     be(0x0040),
	     /* 3F08: if Ana_gain between 4 and 7, use noise_floor2 and */
	     be(0x0070),
	     /* 3F0A: Define noise_floor0(low address) and noise_floor1 */
	     be(0x0101),
	     be(0x0302)), /* 3F0C: Define noise_floor2 and noise_floor3 */

	REGS(be(0x3F10),
	     be(0x0505),  /* 3F10: single k factor 0 */
	     be(0x0505),  /* 3F12: single k factor 1 */
	     be(0x0505),  /* 3F14: single k factor 2 */
	     be(0x01FF),  /* 3F16: cross factor 0 */
	     be(0x01FF),  /* 3F18: cross factor 1 */
	     be(0x01FF),  /* 3F1A: cross factor 2 */
	     be(0x0022)), /* 3F1E */

	/* GTH_THRES_RTN: 4max,4min filtered out of every 46 samples and */
	REGS(be(0x3F2C), be(0x442E)),

	REGS(be(0x3F3E),
	     be(0x0001),  /* 3F3E: 12-bit ADC mode */
	     be(0x1511),  /* 3F40: couple k factor 0 */
	     be(0x1511),  /* 3F42: couple k factor 1 */
	     be(0x0707)), /* 3F44: couple k factor 2 */
};

static void ar0521_power_off_partial(struct ar0521 *sensor, int n_supplies,
				     bool clk_on)
{
	int i;

	/* POR discards on-sensor GRR/slave/sequencer state; drop stale software backup. */
	sensor->slave_backup_valid = false;
	sensor->seq_loaded = false;

	if (clk_on && sensor->extclk)
		clk_disable_unprepare(sensor->extclk);

	if (sensor->reset_gpio)
		gpiod_set_value(sensor->reset_gpio, 1);

	for (i = n_supplies - 1; i >= 0; i--) {
		if (sensor->supplies[i])
			regulator_disable(sensor->supplies[i]);
	}

	if (!IS_ERR_OR_NULL(sensor->pinctrl) && sensor->pins_sleep)
		pinctrl_select_state(sensor->pinctrl, sensor->pins_sleep);
}

static int ar0521_power_off(struct ar0521 *sensor)
{
	ar0521_power_off_partial(sensor, ARRAY_SIZE(ar0521_supply_names),
				 true);
	return 0;
}

static int ar0521_power_on(struct ar0521 *sensor)
{
	unsigned int cnt;
	unsigned int enabled = 0;
	bool clk_on = false;
	int ret;

	if (!IS_ERR_OR_NULL(sensor->pinctrl)) {
		ret = ar0521_light_source_apply_pinctrl_locked(sensor);
		if (ret < 0)
			dev_dbg(sensor->dev, "could not set light source pin state\n");
	}

	for (cnt = 0; cnt < ARRAY_SIZE(ar0521_supply_names); cnt++) {
		if (!sensor->supplies[cnt])
			continue;
		ret = regulator_enable(sensor->supplies[cnt]);
		if (ret < 0)
			goto off;
		enabled = cnt + 1;
		usleep_range(1000, 1500);
	}

	if (sensor->extclk) {
		ret = clk_prepare_enable(sensor->extclk);
		if (ret < 0) {
			dev_err(sensor->dev, "error enabling sensor clock\n");
			goto off;
		}
		clk_on = true;
	}
	usleep_range(1000, 1500);

	if (sensor->reset_gpio)
		gpiod_set_value(sensor->reset_gpio, 0);
	/* Datasheet: >= 45000 extclk cycles after RESET_N deassert. */
	usleep_range(2000, 2500);

	sensor->seq_loaded = false;
	for (cnt = 0; cnt < ARRAY_SIZE(initial_regs); cnt++) {
		u16 first_reg = be16_to_cpu(initial_regs[cnt].data[0]);

		if (first_reg == 0x3D00) {
			if (sensor->hdr_mode == 2)
				continue;
			sensor->seq_loaded = true;
		}
		ret = ar0521_write_regs(sensor, initial_regs[cnt].data,
					initial_regs[cnt].count);
		if (ret)
			goto off;
	}

	ret = ar0521_write_reg(sensor, AR0521_REG_SERIAL_FORMAT,
			       AR0521_REG_SERIAL_FORMAT_MIPI |
			       sensor->lane_count);
	if (ret)
		goto off;

	ret = ar0521_write_reg(sensor, AR0521_REG_HISPI_TEST_MODE,
			       ((0x40 << sensor->lane_count) - 0x40) |
			       AR0521_REG_HISPI_TEST_MODE_LP11);
	if (ret)
		goto off;

	ret = ar0521_write_reg(sensor, AR0521_REG_ROW_SPEED,
			       0x110 | (4 / sensor->lane_count));
	if (ret)
		goto off;

	return 0;
off:
	ar0521_power_off_partial(sensor, enabled, clk_on);
	return ret;
}

static int ar0521_identify(struct ar0521 *sensor)
{
	u16 model;
	u16 rev;
	int ret;

	ret = ar0521_read_reg(sensor, AR0521_REG_MODEL_ID, &model);
	if (ret)
		return ret;

	dev_info(sensor->dev, "model_id 0x%04x at 0x3000\n", model);
	if (model != AR0521_MODEL_ID) {
		dev_err(sensor->dev, "unexpected model_id 0x%04x, want 0x%04x\n",
			model, AR0521_MODEL_ID);
		return -ENODEV;
	}

	ret = ar0521_read_reg(sensor, AR0521_REG_REVISION, &rev);
	if (ret)
		return ret;

	dev_info(sensor->dev, "identified AR0521 model_id=0x%04x revision=0x%04x\n",
		 model, rev);
	return 0;
}

static int ar0521_setup(struct ar0521 *sensor)
{
	int ret;

	ret = ar0521_write_pll(sensor);
	if (ret)
		return ret;

	ret = ar0521_set_geometry(sensor);
	if (ret)
		return ret;

	return 0;
}

static int ar0521_mode_switch(struct ar0521 *sensor, enum ar0521_op_mode new_mode)
{
	enum ar0521_op_mode old_pending = sensor->pending_mode;
	enum ar0521_op_mode old_active = sensor->active_mode;
	bool old_streaming = sensor->streaming;
	int ret = 0;
	int rec_ret;

	if (new_mode > AR0521_TRIGGER_ONE_SHOT)
		return -EINVAL;

	if (!old_streaming) {
		sensor->pending_mode = new_mode;
		atomic_set(&ar0521_fast_trigger_mode,
			   new_mode == AR0521_TRIGGER_ONE_SHOT);
		ar0521_update_ctrl_visibility_locked(sensor, new_mode);
		ar0521_update_exposure_range_locked(sensor, new_mode,
						    sensor->vblank->cur.val);
		return 0;
	}

	if (old_active == new_mode) {
		sensor->pending_mode = new_mode;
		ar0521_update_ctrl_visibility_locked(sensor, new_mode);
		ar0521_update_exposure_range_locked(sensor, new_mode,
						    sensor->vblank->cur.val);
		return 0;
	}

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret < 0)
		return ret;

	sensor->pending_mode = new_mode;
	atomic_set(&ar0521_fast_trigger_mode,
		   new_mode == AR0521_TRIGGER_ONE_SHOT);
	ar0521_update_ctrl_visibility_locked(sensor, new_mode);

	ret = ar0521_stream_off_bits(sensor);
	if (ret)
		goto stop_failed;

	if (old_active == AR0521_TRIGGER_ONE_SHOT) {
		ret = ar0521_exit_slave_locked(sensor);
		if (ret)
			goto restore;
	}

	if (sensor->grr_faulted) {
		ret = ar0521_init_trigger_pwm(sensor);
		if (ret)
			goto restore;
	}

	ret = ar0521_apply_mode_regs_locked(sensor, new_mode);
	if (ret)
		goto restore;

	ret = ar0521_restore_ctrls_for_mode_locked(sensor, new_mode);
	if (ret)
		goto restore;

	ret = ar0521_prepare_mode_stream_locked(sensor, new_mode);
	if (ret)
		goto restore;

	sensor->active_mode = new_mode;
	sensor->streaming = true;
	sensor->grr_faulted = false;
	pm_runtime_put(sensor->dev);
	return 0;

restore:
	sensor->pending_mode = old_pending;
	atomic_set(&ar0521_fast_trigger_mode,
		   old_active == AR0521_TRIGGER_ONE_SHOT);
	ar0521_update_ctrl_visibility_locked(sensor, old_pending);

	/* Even a failed stream-on write may have reached the sensor. */
	rec_ret = ar0521_stream_off_bits(sensor);
	if (rec_ret)
		goto stop_failed;
	rec_ret = ar0521_apply_mode_regs_locked(sensor, old_active);
	if (!rec_ret)
		rec_ret = ar0521_restore_ctrls_for_mode_locked(sensor, old_active);
	if (!rec_ret)
		rec_ret = ar0521_prepare_mode_stream_locked(sensor,
							 old_active);

	if (!rec_ret && old_streaming) {
		sensor->active_mode = old_active;
		sensor->streaming = true;
		if (old_active == AR0521_TRIGGER_ONE_SHOT) {
			__v4l2_ctrl_grab(sensor->vflip, 1);
			__v4l2_ctrl_grab(sensor->hflip, 1);
		}
		pm_runtime_put(sensor->dev);
		return ret;
	}

	/* A failed recovery stream-on may also have reached the sensor. */
	rec_ret = ar0521_stream_off_bits(sensor);
	if (rec_ret)
		goto stop_failed;
	/* Standby confirmed: drop the original stream PM ref. */
	sensor->grr_faulted = true;
	sensor->streaming = false;
	sensor->active_mode = old_pending;
	atomic_set(&ar0521_fast_trigger_mode,
		   sensor->active_mode == AR0521_TRIGGER_ONE_SHOT);
	ar0521_light_source_set_locked(sensor, false);
	__v4l2_ctrl_grab(sensor->vflip, 0);
	__v4l2_ctrl_grab(sensor->hflip, 0);
	pm_runtime_put(sensor->dev);
	pm_runtime_mark_last_busy(sensor->dev);
	pm_runtime_put_autosuspend(sensor->dev);
	return ret;

stop_failed:
	/* Keep the stream PM ref: hardware state is unconfirmed; require stop/start. */
	sensor->pending_mode = old_pending;
	atomic_set(&ar0521_fast_trigger_mode,
		   sensor->active_mode == AR0521_TRIGGER_ONE_SHOT);
	ar0521_update_ctrl_visibility_locked(sensor, old_pending);
	sensor->grr_faulted = true;
	pm_runtime_put(sensor->dev);
	return ret;
}

static int ar0521_set_trigger_shutter_mode_locked(
	struct ar0521 *sensor, enum ar0521_trigger_shutter_mode mode,
	bool allow_live_restart)
{
	bool old_mode = sensor->grr_rearm;
	int ret, rec_ret;

	if (mode != AR0521_TRIGGER_ERS && mode != AR0521_TRIGGER_GRR)
		return -EINVAL;
	if (old_mode == (mode == AR0521_TRIGGER_GRR))
		return 0;
	if (!allow_live_restart && sensor->streaming)
		return -EBUSY;
	if (sensor->hdr_mode || !sensor->streaming ||
	    sensor->active_mode != AR0521_TRIGGER_ONE_SHOT) {
		sensor->grr_rearm = mode == AR0521_TRIGGER_GRR;
		return 0;
	}
	if (!allow_live_restart)
		return -EBUSY;

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret < 0)
		return ret;

	ar0521_light_source_set_locked(sensor, false);
	ret = ar0521_stream_off_bits(sensor);
	if (ret)
		goto stop_failed;
	ret = ar0521_exit_slave_locked(sensor);
	if (ret)
		goto restore_old;

	sensor->grr_rearm = mode == AR0521_TRIGGER_GRR;
	ret = ar0521_apply_mode_regs_locked(sensor, AR0521_TRIGGER_ONE_SHOT);
	if (!ret)
		ret = ar0521_restore_ctrls_for_mode_locked(sensor,
						   AR0521_TRIGGER_ONE_SHOT);
	if (!ret)
		ret = ar0521_prepare_mode_stream_locked(sensor,
							 AR0521_TRIGGER_ONE_SHOT);
	if (!ret) {
		atomic_set(&sensor->grr_phase, AR0521_GRR_IDLE);
		atomic_set(&sensor->ers_phase, AR0521_ERS_IDLE);
		sensor->grr_faulted = false;
		ar0521_light_source_set_locked(sensor,
			(sensor->grr_rearm && sensor->light_source_enabled));
		dev_info(sensor->dev,
			 "trigger shutter switch old_mode=%u new_mode=%u streaming=%u faulted=%u\n",
			 old_mode, sensor->grr_rearm, sensor->streaming,
			 sensor->grr_faulted);
		pm_runtime_put(sensor->dev);
		return 0;
	}

restore_old:
	sensor->grr_rearm = old_mode;
	rec_ret = ar0521_stream_off_bits(sensor);
	if (!rec_ret)
		rec_ret = ar0521_apply_mode_regs_locked(sensor,
						    AR0521_TRIGGER_ONE_SHOT);
	if (!rec_ret)
		rec_ret = ar0521_restore_ctrls_for_mode_locked(sensor,
						   AR0521_TRIGGER_ONE_SHOT);
	if (!rec_ret)
		rec_ret = ar0521_prepare_mode_stream_locked(sensor,
							 AR0521_TRIGGER_ONE_SHOT);
	if (rec_ret)
		goto stop_failed;
	atomic_set(&sensor->ers_phase, AR0521_ERS_IDLE);

	sensor->grr_faulted = false;
	ar0521_light_source_set_locked(sensor,
		(sensor->grr_rearm && sensor->light_source_enabled));
	dev_warn(sensor->dev,
		 "trigger shutter switch rollback old_mode=%u new_mode=%u streaming=%u faulted=%u ret=%d\n",
		 old_mode, mode, sensor->streaming, sensor->grr_faulted, ret);
	pm_runtime_put(sensor->dev);
	return ret;

stop_failed:
	sensor->grr_rearm = old_mode;
	sensor->grr_faulted = true;
	ar0521_light_source_set_locked(sensor, false);
	dev_err(sensor->dev,
		"trigger shutter switch failed old_mode=%u new_mode=%u streaming=%u faulted=%u ret=%d\n",
		old_mode, mode, sensor->streaming, sensor->grr_faulted, ret);
	pm_runtime_put(sensor->dev);
	return ret;
}

static int ar0521_get_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ar0521 *sensor = container_of(ctrl->handler, struct ar0521, ctrls);

	if (ctrl->id == V4L2_CID_AR0521_TRIGGER_SHUTTER_MODE)
		ctrl->val = sensor->grr_rearm ? AR0521_TRIGGER_GRR :
			AR0521_TRIGGER_ERS;
	return 0;
}

static int ar0521_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct ar0521 *sensor = container_of(ctrl->handler, struct ar0521, ctrls);
	enum ar0521_op_mode mode;
	int ret = 0;

	if (ctrl->id == V4L2_CID_AR0521_OP_MODE)
		return ar0521_mode_switch(sensor, ctrl->val);
	if (ctrl->id == V4L2_CID_AR0521_TRIGGER_SHUTTER_MODE)
		return ar0521_set_trigger_shutter_mode_locked(sensor, ctrl->val, true);

	mode = ar0521_ctrl_mode_locked(sensor);

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		ar0521_update_exposure_range_locked(sensor, mode, ctrl->val);
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_ENABLE:
		sensor->light_source_enabled = !!ctrl->val;
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_ACTIVE_LEVEL:
		sensor->light_source_active_level = !!ctrl->val;
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_ADVANCE_US:
		sensor->light_source_advance_us = ctrl->val;
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_OFF_DELAY_US:
		sensor->light_source_off_delay_us = ctrl->val;
		break;
	default:
		break;
	}

	if (!pm_runtime_get_if_in_use(sensor->dev))
		return 0;

	ret = ar0521_group_hold(sensor, true);
	if (ret)
		goto out_pm;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = ar0521_apply_exposure_locked(sensor, mode, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = ar0521_apply_analog_gain_locked(sensor, ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		ret = ar0521_apply_vblank_locked(sensor, ctrl->val);
		if (ret)
			break;
		ret = ar0521_apply_exposure_for_vblank_locked(
			sensor, mode, ctrl->val, sensor->exposure->cur.val);
		break;
	case V4L2_CID_HFLIP:
	case V4L2_CID_VFLIP:
		sensor->format.code = ar0521_mbus_code(sensor);
		ret = ar0521_apply_flip_locked(sensor);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = ar0521_apply_test_pattern_locked(sensor, ctrl->val);
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_ENABLE:
		if (sensor->streaming && sensor->active_mode == AR0521_FREE_RUN)
			ar0521_light_source_set_locked(sensor,
						       sensor->light_source_enabled);
		break;
	case V4L2_CID_AR0521_LIGHT_SOURCE_ACTIVE_LEVEL:
		ret = ar0521_light_source_init_locked(sensor);
		if (ret < 0)
			break;
		if (sensor->streaming && sensor->active_mode == AR0521_FREE_RUN)
			ar0521_light_source_set_locked(sensor,
						       sensor->light_source_enabled);
		break;
	case V4L2_CID_HBLANK:
		ret = ar0521_set_geometry(sensor);
		break;
	default:
		break;
	}

	{
		int hold_ret = ar0521_group_hold(sensor, false);

		if (!ret)
			ret = hold_ret;
	}
	if (ctrl->id == V4L2_CID_EXPOSURE &&
	    mode == AR0521_TRIGGER_ONE_SHOT &&
	    ar0521_use_grr(sensor) && sensor->slave_backup_valid) {
		int grr_ret = ar0521_apply_grr_timing_locked(sensor, ctrl->val);

		if (!ret)
			ret = grr_ret;
	}

out_pm:
	pm_runtime_put(sensor->dev);
	return ret;
}

static int ar0521_apply_hdr_mode_regs_locked(struct ar0521 *sensor)
{
	int ret;

	if (sensor->hdr_mode) {
		/*
		 * 0x0110 (8-bit): bit0=1 enables MIPI Virtual Channel; preserve
		 * 0x0111=0x01 (ccp2_signalling_mode=Data/Strobe).
		 */
		ret = ar0521_write_reg(sensor, AR0521_REG_CCP2_CHANNEL_MODE,
				       0x0101);
		if (ret)
			return ret;
		ret = ar0521_write_reg(sensor, AR0521_REG_MIPI_INTERLEAVE_CTRL2,
				       sensor->hdr_mipi_ctrl2);
		if (ret)
			return ret;
		return ar0521_write_reg(sensor, AR0521_REG_READ_STYLE, 0x0001);
	}

	ret = ar0521_write_reg(sensor, AR0521_REG_MIPI_INTERLEAVE_CTRL2, 0x002B);
	if (ret)
		return ret;
	return ar0521_write_reg(sensor, AR0521_REG_READ_STYLE, 0x0000);
}

static int ar0521_s_stream(struct v4l2_subdev *sd, int enable)
{
	struct ar0521 *sensor = to_ar0521(sd);
	int ret = 0;
	int rb;

	mutex_lock(&sensor->mutex);

	enable = !!enable;
	if (enable == sensor->streaming)
		goto unlock;

	if (!enable) {
		ret = ar0521_stream_off_bits(sensor);
		if (!ret && sensor->active_mode == AR0521_TRIGGER_ONE_SHOT)
			ret = ar0521_exit_slave_locked(sensor);
		ar0521_light_source_set_locked(sensor, false);
		if (!ret) {
			sensor->streaming = false;
			if (sensor->hdr_mode) {
				pm_runtime_put_sync(sensor->dev);
			} else {
				pm_runtime_mark_last_busy(sensor->dev);
				pm_runtime_put_autosuspend(sensor->dev);
			}
		} else
			sensor->grr_faulted = true;
		goto unlock;
	}

	ar0521_update_ctrl_visibility_locked(sensor, sensor->pending_mode);
	atomic_set(&ar0521_fast_trigger_mode,
		   sensor->pending_mode == AR0521_TRIGGER_ONE_SHOT);

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret < 0)
		goto unlock;

	if ((sensor->hdr_mode == 2 && sensor->seq_loaded) ||
	    (sensor->hdr_mode != 2 && !sensor->seq_loaded)) {
		ar0521_power_off(sensor);
		ret = ar0521_power_on(sensor);
		if (ret)
			goto err_standby;
	}

	ret = ar0521_stream_off_bits(sensor);
	if (ret)
		goto err_standby;

	if (sensor->grr_faulted) {
		ret = ar0521_init_trigger_pwm(sensor);
		if (ret)
			goto err_pm;
	}
	ret = ar0521_setup(sensor);
	if (ret)
		goto err_pm;

	ret = ar0521_restore_ctrls_for_mode_locked(sensor, sensor->pending_mode);
	if (ret)
		goto err_pm;

	ret = ar0521_light_source_init_locked(sensor);
	if (ret)
		goto err_pm;

	ret = ar0521_apply_mode_regs_locked(sensor, sensor->pending_mode);
	if (ret)
		goto err_pm;
	ret = ar0521_apply_hdr_mode_regs_locked(sensor);
	if (ret)
		goto err_pm;
	ret = ar0521_prepare_mode_stream_locked(sensor, sensor->pending_mode);
	if (ret)
		goto err_pm;

	sensor->active_mode = sensor->pending_mode;
	sensor->streaming = true;
	sensor->grr_faulted = false;

	if (sensor->active_mode == AR0521_FREE_RUN && sensor->light_source_enabled)
		ar0521_light_source_set_locked(sensor, true);

	goto unlock;

err_pm:
	ar0521_light_source_set_locked(sensor, false);
	rb = ar0521_stream_off_bits(sensor);
	if (rb)
		goto err_standby;
	if (sensor->slave_backup_valid) {
		rb = ar0521_exit_slave_locked(sensor);
		if (rb) {
			dev_err(sensor->dev,
				"s_stream rollback exit_slave failed (%d)\n",
				rb);
			if (!ret)
				ret = rb;
		}
	}
err_standby:
	atomic_set(&ar0521_fast_trigger_mode,
		   sensor->active_mode == AR0521_TRIGGER_ONE_SHOT);
	sensor->grr_faulted = true;
	sensor->streaming = false;
	pm_runtime_put_sync(sensor->dev);
unlock:
	mutex_unlock(&sensor->mutex);
	return ret;
}

static int ar0521_s_power(struct v4l2_subdev *sd, int on)
{
	struct ar0521 *sensor = to_ar0521(sd);
	int ret = 0;

	mutex_lock(&sensor->mutex);

	if (sensor->power_on == !!on)
		goto unlock;

	if (on) {
		ret = pm_runtime_get_sync(sensor->dev);
		if (ret < 0) {
			pm_runtime_put_noidle(sensor->dev);
			goto unlock;
		}
		sensor->power_on = true;
	} else {
		pm_runtime_put(sensor->dev);
		sensor->power_on = false;
	}

unlock:
	mutex_unlock(&sensor->mutex);
	return ret;
}

static int ar0521_g_frame_interval(struct v4l2_subdev *sd,
				   struct v4l2_subdev_frame_interval *fi)
{
	struct ar0521 *sensor = to_ar0521(sd);
	u32 total_height;
	u32 total_width;

	mutex_lock(&sensor->mutex);
	total_width = ar0521_total_width_locked(sensor);
	total_height = ar0521_total_height_locked(sensor);
	fi->interval.numerator = total_height * total_width;
	fi->interval.denominator = AR0521_PIXEL_RATE;
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int ar0521_g_mbus_config(struct v4l2_subdev *sd, unsigned int pad_id,
				struct v4l2_mbus_config *config)
{
	struct ar0521 *sensor = to_ar0521(sd);

	config->type = V4L2_MBUS_CSI2_DPHY;
	config->bus.mipi_csi2.num_data_lanes = sensor->lane_count;
	return 0;
}

static void ar0521_get_hdr_cfg(struct ar0521 *sensor,
			       struct rkmodule_hdr_cfg *hdr_cfg)
{
	memset(hdr_cfg, 0, sizeof(*hdr_cfg));
	hdr_cfg->esp.mode = HDR_NORMAL_VC;
	hdr_cfg->hdr_mode = sensor->hdr_mode ? HDR_X2 : NO_HDR;
}

static int ar0521_get_channel_info(struct ar0521 *sensor,
				   struct rkmodule_channel_info *ch_info)
{
	if (ch_info->index > 3)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	ch_info->width = sensor->format.width;
	ch_info->height = sensor->format.height;
	ch_info->bus_fmt = sensor->format.code;
	ch_info->field = V4L2_FIELD_NONE;
	if (!sensor->hdr_mode) {
		ch_info->vc = 0;
	} else if (ch_info->index == 0) {
		ch_info->vc = sensor->hdr_vc_swap ? 1 : 0;
	} else if (ch_info->index == 1) {
		ch_info->vc = sensor->hdr_vc_swap ? 0 : 1;
	} else {
		ch_info->vc = ch_info->index;
	}
	mutex_unlock(&sensor->mutex);
	return 0;
}

/*
 * Calibrated for AR0521 4-lane 1026 Mbps (1 UI = 975 ps) on RK3576 Samsung
 * DCPHY: per-lane sweeps of DESKEW_CON2 (0x2b020c48/d48/e48/f48, ~30 ps/step)
 * show transition bands at L0=24..26, L1=22..26, L2=23..26, L3=22..26.
 * Setting { 9, 8, 8, 8 } centers all four lanes symmetrically in the open eye
 * instead of leaving the RK3588 EVB default of { 0, 3, 3, 3 }.
 */
static const struct rkmodule_csi_dphy_param ar0521_dcphy_param = {
	.vendor = PHY_VENDOR_SAMSUNG,
	.lp_vol_ref = 3,
	.lp_hys_sw = { 3, 0, 0, 0 },
	.lp_escclk_pol_sel = { 1, 0, 0, 0 },
	.skew_data_cal_clk = { 9, 8, 8, 8 },
	.clk_hs_term_sel = 2,
	.data_hs_term_sel = { 2, 2, 2, 2 },
	.reserved = { 0 },
};

static long ar0521_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct ar0521 *sensor = to_ar0521(sd);
	u32 stream = 0;
	u32 sync_mode = 0;
	long ret = 0;

	switch (cmd) {
	case RKMODULE_GET_MODULE_INFO:
		ar0521_get_module_inf(sensor, (struct rkmodule_inf *)arg);
		break;
	case RKMODULE_GET_CSI_DPHY_PARAM:
		*(struct rkmodule_csi_dphy_param *)arg = ar0521_dcphy_param;
		break;
	case RKMODULE_GET_HDR_CFG:
		mutex_lock(&sensor->mutex);
		ar0521_get_hdr_cfg(sensor, (struct rkmodule_hdr_cfg *)arg);
		mutex_unlock(&sensor->mutex);
		break;
	case RKMODULE_GET_CHANNEL_INFO:
		ret = ar0521_get_channel_info(sensor,
					      (struct rkmodule_channel_info *)arg);
		break;
	case RKMODULE_SET_QUICK_STREAM:
		stream = *((u32 *)arg);
		mutex_lock(&sensor->mutex);
		ret = ar0521_quick_stream(sensor, !!stream);
		mutex_unlock(&sensor->mutex);
		break;
	case RKMODULE_GET_SYNC_MODE:
		*((u32 *)arg) = sensor->hdr_mode ? NO_SYNC_MODE : sensor->sync_mode;
		break;
	case RKMODULE_SET_SYNC_MODE:
		sync_mode = *((u32 *)arg);
		if (sync_mode != NO_SYNC_MODE &&
		    sync_mode != INTERNAL_MASTER_MODE)
			ret = -EINVAL;
		else
			sensor->sync_mode = sync_mode;
		break;
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return ret;
}

#ifdef CONFIG_COMPAT
static long ar0521_compat_ioctl32(struct v4l2_subdev *sd,
				  unsigned int cmd, unsigned long arg)
{
	void __user *up = compat_ptr(arg);
	struct rkmodule_inf *inf;
	struct rkmodule_hdr_cfg *hdr_cfg;
	struct rkmodule_channel_info *ch_info;
	long ret;
	u32 stream = 0;
	u32 sync_mode = 0;

	switch (cmd) {
	case RKMODULE_GET_MODULE_INFO:
		inf = kzalloc(sizeof(*inf), GFP_KERNEL);
		if (!inf)
			return -ENOMEM;
		ret = ar0521_ioctl(sd, cmd, inf);
		if (!ret && copy_to_user(up, inf, sizeof(*inf)))
			ret = -EFAULT;
		kfree(inf);
		break;
	case RKMODULE_GET_HDR_CFG:
		hdr_cfg = kzalloc(sizeof(*hdr_cfg), GFP_KERNEL);
		if (!hdr_cfg)
			return -ENOMEM;
		ret = ar0521_ioctl(sd, cmd, hdr_cfg);
		if (!ret && copy_to_user(up, hdr_cfg, sizeof(*hdr_cfg)))
			ret = -EFAULT;
		kfree(hdr_cfg);
		break;
	case RKMODULE_GET_CHANNEL_INFO:
		ch_info = kzalloc(sizeof(*ch_info), GFP_KERNEL);
		if (!ch_info)
			return -ENOMEM;
		if (copy_from_user(ch_info, up, sizeof(*ch_info)))
			ret = -EFAULT;
		else
			ret = ar0521_ioctl(sd, cmd, ch_info);
		if (!ret && copy_to_user(up, ch_info, sizeof(*ch_info)))
			ret = -EFAULT;
		kfree(ch_info);
		break;
	case RKMODULE_SET_QUICK_STREAM:
		if (copy_from_user(&stream, up, sizeof(stream)))
			return -EFAULT;
		ret = ar0521_ioctl(sd, cmd, &stream);
		break;
	case RKMODULE_GET_SYNC_MODE:
		ret = ar0521_ioctl(sd, cmd, &sync_mode);
		if (!ret && copy_to_user(up, &sync_mode, sizeof(sync_mode)))
			ret = -EFAULT;
		break;
	case RKMODULE_SET_SYNC_MODE:
		if (copy_from_user(&sync_mode, up, sizeof(sync_mode)))
			return -EFAULT;
		ret = ar0521_ioctl(sd, cmd, &sync_mode);
		break;
	case RKMODULE_GET_CSI_DPHY_PARAM: {
		struct rkmodule_csi_dphy_param *dphy_param;

		dphy_param = kzalloc(sizeof(*dphy_param), GFP_KERNEL);
		if (!dphy_param)
			return -ENOMEM;

		ret = ar0521_ioctl(sd, cmd, dphy_param);
		if (!ret && copy_to_user(up, dphy_param, sizeof(*dphy_param)))
			ret = -EFAULT;
		kfree(dphy_param);
		break;
	}
	default:
		ret = -ENOIOCTLCMD;
		break;
	}

	return ret;
}
#endif
static int ar0521_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	struct ar0521 *sensor = to_ar0521(sd);

	if (code->index != 0)
		return -EINVAL;

	code->code = ar0521_mbus_code(sensor);
	return 0;
}

static int ar0521_enum_frame_size(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	struct ar0521 *sensor = to_ar0521(sd);

	if (fse->index >= 1 || fse->code != ar0521_mbus_code(sensor))
		return -EINVAL;

	fse->min_width = AR0521_WIDTH_MIN;
	fse->max_width = AR0521_WIDTH_MAX;
	fse->min_height = AR0521_HEIGHT_MIN;
	fse->max_height = AR0521_HEIGHT_MAX;
	return 0;
}

static void ar0521_clamp_crop_rect(struct v4l2_rect *rect)
{
	s32 max_left;
	s32 max_top;
	s32 left;
	s32 top;

	rect->width = clamp_t(unsigned int, ALIGN(rect->width, 4),
			      AR0521_WIDTH_MIN, AR0521_WIDTH_MAX);
	rect->height = clamp_t(unsigned int, ALIGN(rect->height, 4),
			       AR0521_HEIGHT_MIN, AR0521_HEIGHT_MAX);
	max_left = AR0521_NATIVE_LEFT + AR0521_NATIVE_WIDTH - rect->width;
	max_top = AR0521_NATIVE_TOP + AR0521_NATIVE_HEIGHT - rect->height;
	left = clamp_t(s32, rect->left, AR0521_NATIVE_LEFT, max_left);
	top = clamp_t(s32, rect->top, AR0521_NATIVE_TOP, max_top);
	rect->left = clamp_t(s32, ALIGN(left, 2), AR0521_NATIVE_LEFT, max_left);
	rect->top = clamp_t(s32, ALIGN(top, 2), AR0521_NATIVE_TOP, max_top);
}

/*
 * rkcif_create_dummy_buf() sizes VICAP dummy DMA from this pad op.
 * Without it, max_size stays 0 and STREAMON fails with -ENOMEM.
 */
static int ar0521_enum_frame_interval(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *state,
				      struct v4l2_subdev_frame_interval_enum *fie)
{
	struct ar0521 *sensor = to_ar0521(sd);
	u32 total_width;
	u32 total_height;

	if (fie->index != 0)
		return -EINVAL;
	if (fie->code && fie->code != ar0521_mbus_code(sensor))
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	total_width = ar0521_total_width_locked(sensor);
	total_height = ar0521_total_height_locked(sensor);
	fie->code = ar0521_mbus_code(sensor);
	fie->width = sensor->crop.width;
	fie->height = sensor->crop.height;
	fie->interval.numerator = total_height * total_width;
	fie->interval.denominator = AR0521_PIXEL_RATE;
	mutex_unlock(&sensor->mutex);
	return 0;
}

static int ar0521_get_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct ar0521 *sensor = to_ar0521(sd);
	struct v4l2_mbus_framefmt *format;

	mutex_lock(&sensor->mutex);
	format = ar0521_get_pad_format(sensor, state, fmt->pad, fmt->which);
	format->code = ar0521_mbus_code(sensor);
	fmt->format = *format;
	mutex_unlock(&sensor->mutex);
	return 0;
}

static int ar0521_set_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct ar0521 *sensor = to_ar0521(sd);
	struct v4l2_mbus_framefmt *format;
	struct v4l2_rect *crop;

	mutex_lock(&sensor->mutex);
	if (sensor->streaming && fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		mutex_unlock(&sensor->mutex);
		return -EBUSY;
	}

	crop = ar0521_get_pad_crop(sensor, state, fmt->pad, fmt->which);
	format = ar0521_get_pad_format(sensor, state, fmt->pad, fmt->which);

	/*
	 * media-ctl/set_fmt cannot grow output past the current crop, so a
	 * leftover 1456x1088 ROI (camos) made 2592x1944 look stuck. Expand
	 * the crop toward the default origin when a larger size is asked.
	 * Smaller sizes keep the current origin (ROI).
	 */
	if (fmt->format.width > crop->width ||
	    fmt->format.height > crop->height) {
		struct v4l2_rect rect = *crop;

		rect.width = max_t(u32, fmt->format.width, crop->width);
		rect.height = max_t(u32, fmt->format.height, crop->height);
		if (rect.width >= AR0521_WIDTH_MAX &&
		    rect.height >= AR0521_HEIGHT_MAX) {
			rect.left = AR0521_DEFAULT_LEFT;
			rect.top = AR0521_DEFAULT_TOP;
		}
		ar0521_clamp_crop_rect(&rect);
		*crop = rect;
	}

	format->width = crop->width;
	format->height = crop->height;
	format->code = ar0521_mbus_code(sensor);
	format->field = V4L2_FIELD_NONE;
	format->colorspace = V4L2_COLORSPACE_RAW;
	format->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	format->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	format->xfer_func = V4L2_XFER_FUNC_NONE;

	if (fmt->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		ar0521_setup_hblank(sensor, format->width);
		ar0521_update_vblank_range_locked(sensor);
		ar0521_update_exposure_range_locked(sensor,
						    ar0521_ctrl_mode_locked(sensor),
						    sensor->vblank->cur.val);
	}

	fmt->format = *format;
	mutex_unlock(&sensor->mutex);
	return 0;
}

static int ar0521_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct ar0521 *sensor = to_ar0521(sd);

	mutex_lock(&sensor->mutex);
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = *ar0521_get_pad_crop(sensor, state, sel->pad, sel->which);
		break;
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r.left = AR0521_DEFAULT_LEFT;
		sel->r.top = AR0521_DEFAULT_TOP;
		sel->r.width = AR0521_WIDTH_MAX;
		sel->r.height = AR0521_HEIGHT_MAX;
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = AR0521_NATIVE_LEFT;
		sel->r.top = AR0521_NATIVE_TOP;
		sel->r.width = AR0521_NATIVE_WIDTH;
		sel->r.height = AR0521_NATIVE_HEIGHT;
		break;
	default:
		mutex_unlock(&sensor->mutex);
		return -EINVAL;
	}
	mutex_unlock(&sensor->mutex);
	return 0;
}

static int ar0521_set_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct ar0521 *sensor = to_ar0521(sd);
	struct v4l2_mbus_framefmt *format;
	struct v4l2_rect *crop;
	struct v4l2_rect rect;

	if (sel->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;

	rect = sel->r;
	ar0521_clamp_crop_rect(&rect);

	mutex_lock(&sensor->mutex);
	if (sensor->streaming && sel->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		mutex_unlock(&sensor->mutex);
		return -EBUSY;
	}

	crop = ar0521_get_pad_crop(sensor, state, sel->pad, sel->which);
	format = ar0521_get_pad_format(sensor, state, sel->pad, sel->which);
	*crop = rect;
	format->width = rect.width;
	format->height = rect.height;
	sel->r = rect;

	if (sel->which == V4L2_SUBDEV_FORMAT_ACTIVE) {
		ar0521_setup_hblank(sensor, format->width);
		ar0521_update_vblank_range_locked(sensor);
		ar0521_update_exposure_range_locked(sensor,
						    ar0521_ctrl_mode_locked(sensor),
						    sensor->vblank->cur.val);
	}

	mutex_unlock(&sensor->mutex);
	return 0;
}

#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
static int ar0521_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct ar0521 *sensor = to_ar0521(sd);
	struct v4l2_mbus_framefmt *try_fmt;
	struct v4l2_rect *try_crop;

	mutex_lock(&sensor->mutex);
	try_fmt = v4l2_subdev_get_try_format(sd, fh->state, 0);
	*try_fmt = sensor->format;
	try_crop = v4l2_subdev_get_try_crop(sd, fh->state, 0);
	*try_crop = sensor->crop;
	mutex_unlock(&sensor->mutex);
	return 0;
}
#endif

static const struct v4l2_subdev_core_ops ar0521_subdev_core_ops = {
	.s_power = ar0521_s_power,
	.ioctl = ar0521_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl32 = ar0521_compat_ioctl32,
#endif
	.log_status = v4l2_ctrl_subdev_log_status,
};

static const struct v4l2_subdev_video_ops ar0521_subdev_video_ops = {
	.s_stream = ar0521_s_stream,
	.g_frame_interval = ar0521_g_frame_interval,
};

static const struct v4l2_subdev_pad_ops ar0521_subdev_pad_ops = {
	.enum_mbus_code = ar0521_enum_mbus_code,
	.enum_frame_size = ar0521_enum_frame_size,
	.enum_frame_interval = ar0521_enum_frame_interval,
	.get_fmt = ar0521_get_format,
	.set_fmt = ar0521_set_format,
	.get_selection = ar0521_get_selection,
	.set_selection = ar0521_set_selection,
	.get_mbus_config = ar0521_g_mbus_config,
};

static const struct v4l2_subdev_ops ar0521_subdev_ops = {
	.core = &ar0521_subdev_core_ops,
	.video = &ar0521_subdev_video_ops,
	.pad = &ar0521_subdev_pad_ops,
};

static const struct v4l2_subdev_internal_ops ar0521_internal_ops = {
#ifdef CONFIG_VIDEO_V4L2_SUBDEV_API
	.open = ar0521_open,
#endif
};

static int ar0521_subdev_init(struct ar0521 *sensor)
{
	int ret;

	v4l2_i2c_subdev_init(&sensor->sd, sensor->client, &ar0521_subdev_ops);
	sensor->sd.internal_ops = &ar0521_internal_ops;

	ret = ar0521_ctrls_init(sensor);
	if (ret < 0)
		return ret;

	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;

#if defined(CONFIG_MEDIA_CONTROLLER)
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret < 0) {
		v4l2_ctrl_handler_free(&sensor->ctrls);
		return ret;
	}
#endif
	return 0;
}

static void ar0521_subdev_cleanup(struct ar0521 *sensor)
{
#if defined(CONFIG_MEDIA_CONTROLLER)
	media_entity_cleanup(&sensor->sd.entity);
#endif
	v4l2_ctrl_handler_free(&sensor->ctrls);
}

static int __maybe_unused ar0521_runtime_resume(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ar0521 *sensor = to_ar0521(sd);

	return ar0521_power_on(sensor);
}

static int __maybe_unused ar0521_runtime_suspend(struct device *dev)
{
	struct i2c_client *client = to_i2c_client(dev);
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ar0521 *sensor = to_ar0521(sd);

	ar0521_power_off(sensor);
	return 0;
}

static const struct dev_pm_ops ar0521_pm_ops = {
	SET_RUNTIME_PM_OPS(ar0521_runtime_suspend, ar0521_runtime_resume, NULL)
};

static int ar0521_get_optional_supply(struct device *dev, const char *name,
				      struct regulator **out)
{
	struct regulator *reg;

	reg = devm_regulator_get_optional(dev, name);
	if (IS_ERR(reg)) {
		if (PTR_ERR(reg) == -ENODEV) {
			*out = NULL;
			return 0;
		}
		return PTR_ERR(reg);
	}

	*out = reg;
	return 0;
}

static int ar0521_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct device_node *node = dev->of_node;
	struct v4l2_fwnode_endpoint ep = {
		.bus_type = V4L2_MBUS_CSI2_DPHY
	};
	struct fwnode_handle *endpoint;
	const char *sync_mode_name = NULL;
	struct v4l2_subdev *sd;
	struct ar0521 *sensor;
	char facing[2];
	u32 trigger_mode = AR0521_FREE_RUN;
	unsigned int i;
	int ret;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -EIO;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	ret = of_property_read_u32(node, RKMODULE_CAMERA_MODULE_INDEX,
				   &sensor->module_index);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_MODULE_FACING,
				       &sensor->module_facing);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_MODULE_NAME,
				       &sensor->module_name);
	ret |= of_property_read_string(node, RKMODULE_CAMERA_LENS_NAME,
				       &sensor->len_name);
	if (ret) {
		dev_err(dev, "could not get module information\n");
		return -EINVAL;
	}

	sensor->dev = dev;
	sensor->client = client;
	sensor->sync_mode = INTERNAL_MASTER_MODE;
	sensor->lane_count = AR0521_NUM_DATA_LANES;
	sensor->grr_rearm = true;

	ret = of_property_read_string(node, RKMODULE_CAMERA_SYNC_MODE,
				      &sync_mode_name);
	if (!ret) {
		if (strcmp(sync_mode_name, RKMODULE_INTERNAL_MASTER_MODE) != 0)
			dev_warn(dev,
				 "sync-mode '%s' unsupported, forcing internal_master\n",
				 sync_mode_name);
	} else if (ret != -EINVAL) {
		dev_warn(dev, "failed to read sync-mode (%d)\n", ret);
	}

	ret = of_property_read_u32(node, OF_AR0521_TRIGGER_MODE, &trigger_mode);
	if (ret || trigger_mode > AR0521_TRIGGER_ONE_SHOT)
		trigger_mode = AR0521_FREE_RUN;
	sensor->pending_mode = trigger_mode;
	sensor->active_mode = trigger_mode;

	endpoint = fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0,
						   FWNODE_GRAPH_ENDPOINT_NEXT);
	if (!endpoint) {
		dev_err(dev, "endpoint node not found\n");
		return -EINVAL;
	}

	ret = v4l2_fwnode_endpoint_parse(endpoint, &ep);
	fwnode_handle_put(endpoint);
	if (ret) {
		dev_err(dev, "could not parse endpoint\n");
		return ret;
	}

	if (ep.bus_type != V4L2_MBUS_CSI2_DPHY) {
		dev_err(dev, "invalid bus type, must be MIPI CSI2\n");
		return -EINVAL;
	}

	sensor->lane_count = ep.bus.mipi_csi2.num_data_lanes;
	switch (sensor->lane_count) {
	case 1:
	case 2:
	case 4:
		break;
	default:
		dev_err(dev, "invalid number of MIPI data lanes\n");
		return -EINVAL;
	}
	sensor->extclk = devm_clk_get_optional(dev, "extclk");
	if (IS_ERR(sensor->extclk))
		return dev_err_probe(dev, PTR_ERR(sensor->extclk),
				     "failed to get extclk\n");

	if (sensor->extclk) {
		sensor->extclk_freq = clk_get_rate(sensor->extclk);
		if (!sensor->extclk_freq)
			sensor->extclk_freq = AR0521_EXTCLK_DEFAULT;
	} else {
		sensor->extclk_freq = AR0521_EXTCLK_DEFAULT;
		dev_info(dev, "no extclk, using on-module crystal default %u Hz\n",
			 sensor->extclk_freq);
	}

	if (sensor->extclk_freq < AR0521_EXTCLK_MIN ||
	    sensor->extclk_freq > AR0521_EXTCLK_MAX) {
		dev_err(dev, "extclk frequency out of range: %u Hz\n",
			sensor->extclk_freq);
		return -EINVAL;
	}

	if (sensor->extclk_freq != AR0521_EXTCLK_EXPECTED)
		dev_warn(dev,
			 "extclk %u Hz != expected %u Hz (Table5 27 MHz)\n",
			 sensor->extclk_freq, AR0521_EXTCLK_EXPECTED);

	for (i = 0; i < ARRAY_SIZE(ar0521_supply_names); i++) {
		ret = ar0521_get_optional_supply(dev, ar0521_supply_names[i],
						 &sensor->supplies[i]);
		if (ret)
			return dev_err_probe(dev, ret, "failed to get %s\n",
					     ar0521_supply_names[i]);
	}

	sensor->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						     GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->reset_gpio),
				     "failed to get reset-gpios\n");

	sensor->hdr_mode = 0;
	sensor->hdr_vc_swap = 0;
	sensor->hdr_ratio = 8;
	sensor->hdr_mipi_ctrl2 = 0x012C;
	sensor->trigger_pulse_us = AR0521_TRIGGER_PULSE_US_DEFAULT;
	ret = of_property_read_u32(node, OF_AR0521_TRIGGER_PULSE_US,
				   &trigger_mode);
	if (!ret) {
		if (trigger_mode < AR0521_TRIGGER_PULSE_US_MIN ||
		    trigger_mode > AR0521_TRIGGER_PULSE_US_MAX)
			dev_warn(dev,
				 "trigger pulse width %u us out of range, default %u us\n",
				 trigger_mode, AR0521_TRIGGER_PULSE_US_DEFAULT);
		else
			sensor->trigger_pulse_us = trigger_mode;
	} else if (ret != -EINVAL) {
		return dev_err_probe(dev, ret,
				     "failed to read trigger pulse width\n");
	}

	sensor->light_source_gpio = devm_gpiod_get_optional(dev, "light-source",
							    GPIOD_ASIS);
	if (IS_ERR(sensor->light_source_gpio))
		return dev_err_probe(dev, PTR_ERR(sensor->light_source_gpio),
				     "failed to get light-source-gpios\n");
	{
		const char *active_level_name = NULL;

		ret = of_property_read_string(node, "light-source-active-level",
					      &active_level_name);
		if (!ret && active_level_name) {
			if (strcmp(active_level_name, "high") == 0)
				sensor->light_source_active_level = true;
			else if (strcmp(active_level_name, "low") != 0)
				dev_warn(dev,
					 "invalid light-source-active-level '%s', defaulting to low\n",
					 active_level_name);
		} else if (ret != -EINVAL) {
			dev_warn(dev,
				 "failed to read light-source-active-level (%d)\n",
				 ret);
		}
	}

	of_property_read_u32(node, "light-source-exposure-advance-us",
			     &sensor->light_source_advance_us);
	of_property_read_u32(node, "light-source-exposure-off-delay-us",
			     &sensor->light_source_off_delay_us);
	if (sensor->light_source_advance_us > 100000)
		sensor->light_source_advance_us = 100000;
	if (sensor->light_source_off_delay_us > 1000000)
		sensor->light_source_off_delay_us = 1000000;

	sensor->trigger_pwm = ar0521_devm_pwm_get_optional(dev, "trigger");
	if (IS_ERR(sensor->trigger_pwm))
		return dev_err_probe(dev, PTR_ERR(sensor->trigger_pwm),
				     "failed to get trigger pwm\n");
	if (sensor->trigger_pwm) {
		ret = devm_add_action_or_reset(dev, ar0521_disable_trigger_pwm,
					      sensor->trigger_pwm);
		if (ret)
			return ret;
	}

	sensor->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(sensor->pinctrl)) {
		sensor->pins_default =
			pinctrl_lookup_state(sensor->pinctrl,
					     OF_CAMERA_PINCTRL_STATE_DEFAULT);
		if (IS_ERR(sensor->pins_default))
			sensor->pins_default =
				pinctrl_lookup_state(sensor->pinctrl, "default");
		if (IS_ERR(sensor->pins_default))
			sensor->pins_default = NULL;
		sensor->pins_sleep =
			pinctrl_lookup_state(sensor->pinctrl,
					     OF_CAMERA_PINCTRL_STATE_SLEEP);
		if (IS_ERR(sensor->pins_sleep))
			sensor->pins_sleep = NULL;
		sensor->pins_active_high =
			pinctrl_lookup_state(sensor->pinctrl, "active-high");
		if (IS_ERR(sensor->pins_active_high))
			sensor->pins_active_high = NULL;
	} else {
		sensor->pinctrl = NULL;
	}

	mutex_init(&sensor->mutex);
	mutex_init(&sensor->grr_gate_lock);
	sensor->grr_reclose_wq = alloc_workqueue("ar0521-grr-reclose",
						 WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!sensor->grr_reclose_wq) {
		ret = -ENOMEM;
		goto err_destroy_mutex;
	}
	spin_lock_init(&sensor->grr_irq_lock);
	spin_lock_init(&sensor->ers_irq_lock);
	init_completion(&sensor->grr_start);
	init_completion(&sensor->grr_end);
	init_completion(&sensor->grr_reclose);
	init_completion(&sensor->ers_fs);
	init_completion(&sensor->ers_fe);
	init_completion(&sensor->ers_off);
	INIT_WORK(&sensor->grr_reclose_work, ar0521_grr_reclose_work);
	INIT_WORK(&sensor->ers_stream_off_work, ar0521_ers_stream_off_work);
	sensor->grr_reclose_ret = -EINPROGRESS;
	sensor->ers_last_ret = -EINPROGRESS;
	atomic_set(&sensor->grr_phase, AR0521_GRR_IDLE);
	atomic_set(&sensor->ers_phase, AR0521_ERS_IDLE);
	atomic_set(&sensor->grr_released, 0);
	atomic_set(&sensor->grr_release_requested, 0);

	ret = ar0521_power_on(sensor);
	if (ret)
		goto err_destroy_mutex;

	ret = ar0521_identify(sensor);
	if (ret)
		goto err_power;

	ret = ar0521_init_trigger_pwm(sensor);
	if (ret)
		goto err_power;

	ret = ar0521_light_source_init_locked(sensor);
	if (ret)
		dev_warn(dev, "failed to initialize light source gpio (%d)\n",
			 ret);

	sensor->crop.left = AR0521_DEFAULT_LEFT;
	sensor->crop.top = AR0521_DEFAULT_TOP;
	sensor->crop.width = AR0521_WIDTH_MAX;
	sensor->crop.height = AR0521_HEIGHT_MAX;
	sensor->format.width = AR0521_WIDTH_MAX;
	sensor->format.height = AR0521_HEIGHT_MAX;
	sensor->format.code = MEDIA_BUS_FMT_SGRBG12_1X12;
	sensor->format.field = V4L2_FIELD_NONE;
	sensor->format.colorspace = V4L2_COLORSPACE_RAW;
	sensor->format.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	sensor->format.quantization = V4L2_QUANTIZATION_FULL_RANGE;
	sensor->format.xfer_func = V4L2_XFER_FUNC_NONE;

	ret = ar0521_subdev_init(sensor);
	if (ret)
		goto err_power;

	sd = &sensor->sd;
	memset(facing, 0, sizeof(facing));
	facing[0] = strcmp(sensor->module_facing, "back") == 0 ? 'b' : 'f';
	snprintf(sd->name, sizeof(sd->name), "m%02d_%s_%s %s",
		 sensor->module_index, facing, AR0521_NAME, dev_name(dev));

	pm_runtime_set_active(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_enable(dev);

	ret = v4l2_async_register_subdev_sensor(sd);
	if (ret)
		goto err_pm;

	sensor->grr_frame_notifier.notifier_call = ar0521_grr_frame_notify;
	ret = rk_camera_frame_register(&sensor->grr_frame_notifier);
	if (ret)
		goto err_subdev;

	ret = device_add_group(dev, &ar0521_attr_group);
	if (ret)
		goto err_frame_notifier;
	sensor->sysfs_registered = true;

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_put_autosuspend(dev);

	dev_info(dev, "driver version: %02x.%02x.%02x, default mode: %s\n",
		 DRIVER_VERSION >> 16,
		 (DRIVER_VERSION & 0xff00) >> 8,
		 DRIVER_VERSION & 0x00ff,
		 ar0521_op_mode_name(sensor->pending_mode));
	dev_info(dev,
		 "PLL regs: extclk=%u pre=%u mult1=%u mult2=%u (odd M as written)\n",
		 sensor->extclk_freq, AR0521_PLL_PRE,
		 AR0521_PLL1_MULT_REG, AR0521_PLL2_MULT_REG);
	dev_info(dev,
		 "PLL eff: mult1=%u mult2=%u VCO1=%llu VCO2=%llu vt=%llu word=%llu\n",
		 AR0521_PLL1_MULT_EFF, AR0521_PLL2_MULT_EFF,
		 AR0521_PLL1_VCO_HZ, AR0521_PLL2_VCO_HZ,
		 AR0521_VT_PIX_CLK_HZ, AR0521_WORD_CLK_HZ);
	dev_info(dev,
		 "MIPI: bitrate/lane=%llu link_freq=%lld pixel_rate=%llu lanes=%u RAW12\n",
		 AR0521_MIPI_BITRATE_PER_LANE_HZ, AR0521_LINK_FREQ_HZ,
		 AR0521_PIXEL_RATE, sensor->lane_count);
	dev_info(dev, "sync mode: %s\n",
		 ar0521_sync_mode_name(sensor->sync_mode));
	if (sensor->trigger_pwm)
		dev_info(dev,
			 "trigger pwm ready: default high pulse=%u us idle-low\n",
			 sensor->trigger_pulse_us);

	atomic_set(&ar0521_fast_trigger_mode,
		   sensor->active_mode == AR0521_TRIGGER_ONE_SHOT);
	atomic_set(&ar0521_default_bls_12bit, AR0521_BLS_12BIT_DEFAULT);

	return 0;

err_frame_notifier:
	rk_camera_frame_unregister(&sensor->grr_frame_notifier);
err_subdev:
	if (sensor->sysfs_registered)
		device_remove_group(dev, &ar0521_attr_group);
	v4l2_async_unregister_subdev(sd);
err_pm:
	pm_runtime_disable(dev);
	pm_runtime_put_noidle(dev);
	ar0521_subdev_cleanup(sensor);
err_power:
	ar0521_power_off(sensor);
err_destroy_mutex:
	if (sensor->grr_reclose_wq)
		destroy_workqueue(sensor->grr_reclose_wq);
	mutex_destroy(&sensor->grr_gate_lock);
	mutex_destroy(&sensor->mutex);
	return ret;
}

static void ar0521_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct ar0521 *sensor = to_ar0521(sd);

	atomic_set(&ar0521_fast_trigger_mode, 0);
	atomic_set(&ar0521_default_bls_12bit, 0);

	if (sensor->sysfs_registered)
		device_remove_group(&client->dev, &ar0521_attr_group);
	rk_camera_frame_unregister(&sensor->grr_frame_notifier);
	destroy_workqueue(sensor->grr_reclose_wq);
	v4l2_async_unregister_subdev(sd);
	ar0521_subdev_cleanup(sensor);
	mutex_destroy(&sensor->grr_gate_lock);
	mutex_destroy(&sensor->mutex);

	pm_runtime_disable(sensor->dev);
	if (!pm_runtime_status_suspended(sensor->dev))
		ar0521_power_off(sensor);
	pm_runtime_set_suspended(sensor->dev);
}

static const struct of_device_id ar0521_dt_ids[] = {
	{ .compatible = "onnn,ar0521" },
	{ }
};
MODULE_DEVICE_TABLE(of, ar0521_dt_ids);

static struct i2c_driver ar0521_i2c_driver = {
	.driver = {
		.name = AR0521_NAME,
		.pm = &ar0521_pm_ops,
		.of_match_table = ar0521_dt_ids,
	},
	.probe_new = ar0521_probe,
	.remove = ar0521_remove,
};

module_i2c_driver(ar0521_i2c_driver);

MODULE_DESCRIPTION("AR0521 MIPI Camera subdev driver");
MODULE_AUTHOR("Krzysztof Hałasa <khalasa@piap.pl>");
MODULE_LICENSE("GPL");
