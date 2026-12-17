// SPDX-License-Identifier: GPL-2.0
/*
 * trigger-dev: Generic GPIO input device that triggers camera single-frame capture
 *
 * Features:
 * - GPIO input (edge interrupt)
 * - Press/release prints: "down"(red) / "up"
 * - Two input modes:
 *   1. button: debounce + press/release state machine, safe for keys
 *   2. edge: fast active-edge trigger, suitable for clean external pulses
 * - Two trigger modes (lower latency first):
 *   1. trigger-output-gpios: directly pulse GPIO (e.g. camera FSIN) - minimal latency
 *   2. trigger-path: write to sysfs "echo 1 > ..." - fallback for software trigger
 * - Optional result LEDs: ok-led-gpios / ng-led-gpios; sysfs "result" (ok/ng/off),
 *   "result_led_enable"; each external trigger clears LEDs before camera action.
 * - Runtime gate: sysfs "enable" (0/1). Disabling masks the input IRQ, cancels
 *   queued work and drops pending triggers before returning.
 *
 * When trigger-output-gpios is set, keep a single owner for that output GPIO.
 * If another node already claims the same pin, remove one side in DT.
 */

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>

#define TRIGGER_DEV_MODNAME "trigger-dev"

#define ANSI_RED   "\033[1;31m"
#define ANSI_RESET "\033[0m"

enum trigger_dev_input_mode {
	TRIGGER_DEV_INPUT_MODE_EDGE = 0,
	TRIGGER_DEV_INPUT_MODE_BUTTON,
};

enum trigger_dev_result_led {
	TRIGGER_DEV_RESULT_NONE = 0,
	TRIGGER_DEV_RESULT_OK,
	TRIGGER_DEV_RESULT_NG,
};

enum trigger_dev_activation {
	TRIGGER_DEV_ACT_RISING_EDGE = 0,
	TRIGGER_DEV_ACT_FALLING_EDGE,
	TRIGGER_DEV_ACT_ANY_EDGE,
	TRIGGER_DEV_ACT_LEVEL_HIGH,
	TRIGGER_DEV_ACT_LEVEL_LOW,
};

struct trigger_dev_line_event {
	u64	seq;
	u64	ts_ns;
	u8	level;
};

struct trigger_dev {
	struct device		*dev;
	struct gpio_desc	*input_gpiod;
	int			irq;
	/* 外部触发总门闩；默认开启，模式/ROI 切换期间由 sysfs enable 关闭 */
	bool			enabled;
	/* Serialize complete enable transitions; workers use gate_mutex per action. */
	struct mutex		config_mutex;
	struct mutex		gate_mutex;
	enum trigger_dev_input_mode input_mode;

	/* Input device */
	struct input_dev	*input;
	u32			key_code;
	bool			pressed;

	/* Debounce (us). If 0, handle state immediately (no debounce). */
	u32			debounce_us;
	u32			debounce_ms;
	struct hrtimer		debounce_timer;
	raw_spinlock_t		debounce_lock;
	bool			debounced_active;
	bool			debounce_pending;
	bool			debounce_target;
	struct delayed_work	debounce_work;

	/* Input polarity, activation mode, holdoff and delay */
	bool			line_inverter;
	enum trigger_dev_activation trigger_activation;
	u32			trigger_delay_us;
	struct hrtimer		delay_timer;
	bool			delay_pending;
	struct hrtimer		level_timer;
	u32			level_interval_us;

	/* Post-trigger holdoff/lockout (us). 0 disables lockout. */
	u32			holdoff_us;
	raw_spinlock_t		holdoff_lock;
	bool			has_last_trigger;
	u64			last_trigger_ns;

	/* Trigger action: direct GPIO pulse (Mode A), DT: trigger-output-gpios */
	struct gpio_desc	*output_gpiod;
	/* 单次脉冲宽度(us)，DT: trigger-output-pulse-us，默认 50 */
	u32			output_pulse_us;
	/* 每次外部触发产生的脉冲个数，DT: trigger-output-pulse-count，默认 1 */
	u32			output_pulse_count;
	/* 多脉冲时脉冲间隔(us)，DT: trigger-output-pulse-interval-us，0=无间隔 */
	u32			output_pulse_interval_us;

	/* Trigger action: write payload to sysfs path (Mode B), DT: trigger-paths / trigger-path */
	char			*trigger_path;
	char			**trigger_paths;
	unsigned int		num_trigger_paths;
	/* 写入 sysfs 的内容，DT: trigger-value，默认 "1\n" */
	char			*trigger_payload;
	size_t			trigger_payload_len;

	/* 运行时模式：true=GPIO 直连(Mode A)，false=sysfs(Mode B)；两者都配置时优先 GPIO */
	bool			mode_use_gpio;
	struct mutex		mode_mutex;


	/* 结果指示灯：DT ok-led-gpios / ng-led-gpios；逻辑 0=inactive(灭) 1=active(亮) */
	struct gpio_desc	*ok_led_gpiod;
	struct gpio_desc	*ng_led_gpiod;
	bool			result_led_enable;
	enum trigger_dev_result_led result_led;
	struct mutex		led_mutex;

	atomic_t		trigger_pending;
	struct work_struct	trigger_work;

	/* Debug stats */
	atomic64_t		irq_count;
	atomic64_t		trigger_started_count;
	atomic64_t		trigger_ok_count;
	atomic64_t		trigger_fail_count;
	atomic64_t		trigger_suppressed_count;
	atomic64_t		gate_pending_dropped;
	atomic64_t		gate_irq_count;
	atomic64_t		glitch_dropped_count;
	atomic64_t		holdoff_dropped_count;
	u32			max_pending;
	u64			last_irq_ns;

	/* Line0 edge event ring buffer for real-time monitoring */
	raw_spinlock_t		event_lock;
	struct trigger_dev_line_event *event_ring;
	u64			event_seq;
	u32			event_count;
	s8			event_last_level;
	struct work_struct	line_event_notify_work;
};

#define TRIGGER_OUTPUT_PULSE_US_DEFAULT	50
#define TRIGGER_OUTPUT_PULSE_COUNT_DEFAULT	1
#define TRIGGER_DEV_DEBOUNCE_MAX_US	1000000U
#define TRIGGER_DEV_HOLDOFF_MAX_US	10000000U
#define TRIGGER_DEV_DELAY_MAX_US	10000000U
#define TRIGGER_DEV_LEVEL_INTERVAL_DEFAULT_US	33333U
#define TRIGGER_DEV_EVENT_RING_SIZE	128U
#define TRIGGER_DEV_EVENT_SHOW_MAX	96U

static const char *trigger_dev_input_mode_name(enum trigger_dev_input_mode mode)
{
	switch (mode) {
	case TRIGGER_DEV_INPUT_MODE_BUTTON:
		return "button";
	case TRIGGER_DEV_INPUT_MODE_EDGE:
	default:
		return "edge";
	}
}

static int trigger_dev_parse_input_mode(const char *buf,
					enum trigger_dev_input_mode *mode)
{
	if (sysfs_streq(buf, "edge") || sysfs_streq(buf, "pulse")) {
		*mode = TRIGGER_DEV_INPUT_MODE_EDGE;
		return 0;
	}

	if (sysfs_streq(buf, "button")) {
		*mode = TRIGGER_DEV_INPUT_MODE_BUTTON;
		return 0;
	}

	return -EINVAL;
}

static const char *trigger_dev_activation_name(enum trigger_dev_activation act)
{
	switch (act) {
	case TRIGGER_DEV_ACT_FALLING_EDGE:
		return "falling_edge";
	case TRIGGER_DEV_ACT_ANY_EDGE:
		return "any_edge";
	case TRIGGER_DEV_ACT_LEVEL_HIGH:
		return "level_high";
	case TRIGGER_DEV_ACT_LEVEL_LOW:
		return "level_low";
	case TRIGGER_DEV_ACT_RISING_EDGE:
	default:
		return "rising_edge";
	}
}

static int trigger_dev_parse_activation(const char *buf,
					enum trigger_dev_activation *act)
{
	if (sysfs_streq(buf, "rising_edge") || sysfs_streq(buf, "RisingEdge")) {
		*act = TRIGGER_DEV_ACT_RISING_EDGE;
		return 0;
	}
	if (sysfs_streq(buf, "falling_edge") || sysfs_streq(buf, "FallingEdge")) {
		*act = TRIGGER_DEV_ACT_FALLING_EDGE;
		return 0;
	}
	if (sysfs_streq(buf, "any_edge") || sysfs_streq(buf, "AnyEdge")) {
		*act = TRIGGER_DEV_ACT_ANY_EDGE;
		return 0;
	}
	if (sysfs_streq(buf, "level_high") || sysfs_streq(buf, "LevelHigh")) {
		*act = TRIGGER_DEV_ACT_LEVEL_HIGH;
		return 0;
	}
	if (sysfs_streq(buf, "level_low") || sysfs_streq(buf, "LevelLow")) {
		*act = TRIGGER_DEV_ACT_LEVEL_LOW;
		return 0;
	}
	return -EINVAL;
}

static int trigger_dev_apply_inverter(struct trigger_dev *tdev, int raw_val)
{
	int active;

	if (raw_val < 0)
		return raw_val;

	active = !!raw_val;
	if (READ_ONCE(tdev->line_inverter))
		active = !active;
	return active;
}

static int trigger_dev_read_logic_nolock(struct trigger_dev *tdev)
{
	return trigger_dev_apply_inverter(tdev, gpiod_get_value(tdev->input_gpiod));
}

static int trigger_dev_read_logic_cansleep(struct trigger_dev *tdev)
{
	return trigger_dev_apply_inverter(tdev, gpiod_get_value_cansleep(tdev->input_gpiod));
}

static bool trigger_dev_is_level_mode(enum trigger_dev_activation act)
{
	return act == TRIGGER_DEV_ACT_LEVEL_HIGH || act == TRIGGER_DEV_ACT_LEVEL_LOW;
}

static bool trigger_dev_level_matches(enum trigger_dev_activation act, bool active)
{
	if (act == TRIGGER_DEV_ACT_LEVEL_HIGH)
		return active;
	if (act == TRIGGER_DEV_ACT_LEVEL_LOW)
		return !active;
	return false;
}

static bool trigger_dev_transition_triggers(enum trigger_dev_activation act,
					    bool old_active, bool new_active)
{
	switch (act) {
	case TRIGGER_DEV_ACT_FALLING_EDGE:
		return old_active && !new_active;
	case TRIGGER_DEV_ACT_ANY_EDGE:
		return old_active != new_active;
	case TRIGGER_DEV_ACT_LEVEL_HIGH:
		return new_active;
	case TRIGGER_DEV_ACT_LEVEL_LOW:
		return !new_active;
	case TRIGGER_DEV_ACT_RISING_EDGE:
	default:
		return !old_active && new_active;
	}
}

static u32 trigger_dev_effective_level_interval_us(struct trigger_dev *tdev)
{
	u32 interval = READ_ONCE(tdev->level_interval_us);
	u32 holdoff = READ_ONCE(tdev->holdoff_us);

	if (!interval)
		interval = TRIGGER_DEV_LEVEL_INTERVAL_DEFAULT_US;
	if (holdoff > interval)
		interval = holdoff;
	if (interval < 1000U)
		interval = 1000U;
	return interval;
}

static void trigger_dev_sync_level_timer_locked(struct trigger_dev *tdev)
{
	enum trigger_dev_activation act = READ_ONCE(tdev->trigger_activation);
	bool want = READ_ONCE(tdev->enabled) &&
		    READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_EDGE &&
		    trigger_dev_is_level_mode(act) &&
		    trigger_dev_level_matches(act, tdev->debounced_active);

	if (want) {
		u32 interval_us = trigger_dev_effective_level_interval_us(tdev);

		if (!hrtimer_active(&tdev->level_timer))
			hrtimer_start(&tdev->level_timer,
				      ns_to_ktime((u64)interval_us * 1000ULL),
				      HRTIMER_MODE_REL_HARD);
	} else {
		hrtimer_try_to_cancel(&tdev->level_timer);
	}
}

static bool trigger_dev_try_enqueue_trigger(struct trigger_dev *tdev);

static unsigned int
trigger_dev_irq_type_for_config(struct trigger_dev *tdev,
				enum trigger_dev_input_mode mode,
				u32 debounce_us)
{
	return IRQ_TYPE_EDGE_BOTH;
}

static void trigger_dev_line_event_notify_work(struct work_struct *work)
{
	struct trigger_dev *tdev =
		container_of(work, struct trigger_dev, line_event_notify_work);

	sysfs_notify(&tdev->dev->kobj, NULL, "line_events");
	sysfs_notify(&tdev->dev->kobj, NULL, "line_status");
}

static void trigger_dev_push_line_event_locked(struct trigger_dev *tdev,
					       u64 ts_ns, u8 level)
{
	u64 idx = tdev->event_seq & (TRIGGER_DEV_EVENT_RING_SIZE - 1U);

	if (!tdev->event_ring)
		return;

	tdev->event_ring[idx].seq = tdev->event_seq;
	tdev->event_ring[idx].ts_ns = ts_ns;
	tdev->event_ring[idx].level = level;
	tdev->event_seq++;
	if (tdev->event_count < TRIGGER_DEV_EVENT_RING_SIZE)
		tdev->event_count++;
	tdev->event_last_level = (s8)level;
}

static void trigger_dev_record_line_event(struct trigger_dev *tdev, u8 level)
{
	unsigned long flags;
	u64 now_ns = ktime_get_ns();
	u8 norm_level = level ? 1U : 0U;

	raw_spin_lock_irqsave(&tdev->event_lock, flags);
	if (tdev->event_count > 0 && tdev->event_last_level == (s8)norm_level) {
		u64 pulse_ns = now_ns > 1000ULL ? (now_ns - 1000ULL) : now_ns;

		trigger_dev_push_line_event_locked(tdev, pulse_ns, 1U - norm_level);
	}
	trigger_dev_push_line_event_locked(tdev, now_ns, norm_level);
	raw_spin_unlock_irqrestore(&tdev->event_lock, flags);

	schedule_work(&tdev->line_event_notify_work);
}

static int trigger_dev_refresh_pressed_state(struct trigger_dev *tdev)
{
	unsigned long flags;
	int val;

	val = trigger_dev_read_logic_cansleep(tdev);
	if (val < 0)
		return val;

	raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
	tdev->pressed = !!val;
	tdev->debounced_active = !!val;
	tdev->debounce_pending = false;
	raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
	return 0;
}

static int trigger_dev_set_input_mode(struct trigger_dev *tdev,
				      enum trigger_dev_input_mode mode)
{
	u32 debounce_us;
	unsigned int irq_type;
	int ret;

	mutex_lock(&tdev->config_mutex);
	debounce_us = READ_ONCE(tdev->debounce_us);
	irq_type = trigger_dev_irq_type_for_config(tdev, mode, debounce_us);

	disable_irq(tdev->irq);
	hrtimer_cancel(&tdev->debounce_timer);
	cancel_delayed_work_sync(&tdev->debounce_work);

	ret = irq_set_irq_type(tdev->irq, irq_type);
	if (!ret) {
		ret = trigger_dev_refresh_pressed_state(tdev);
		if (!ret)
			WRITE_ONCE(tdev->input_mode, mode);
	}

	enable_irq(tdev->irq);
	mutex_unlock(&tdev->config_mutex);
	return ret;
}

static int trigger_dev_set_debounce_us(struct trigger_dev *tdev, u32 debounce_us)
{
	enum trigger_dev_input_mode mode;
	unsigned int irq_type;
	int ret;

	if (debounce_us > TRIGGER_DEV_DEBOUNCE_MAX_US)
		return -EINVAL;

	mutex_lock(&tdev->config_mutex);
	mode = READ_ONCE(tdev->input_mode);
	irq_type = trigger_dev_irq_type_for_config(tdev, mode, debounce_us);

	disable_irq(tdev->irq);
	hrtimer_cancel(&tdev->debounce_timer);
	cancel_delayed_work_sync(&tdev->debounce_work);

	ret = irq_set_irq_type(tdev->irq, irq_type);
	if (!ret) {
		ret = trigger_dev_refresh_pressed_state(tdev);
		if (!ret) {
			WRITE_ONCE(tdev->debounce_us, debounce_us);
			WRITE_ONCE(tdev->debounce_ms, debounce_us / 1000U);
		}
	}

	enable_irq(tdev->irq);
	mutex_unlock(&tdev->config_mutex);
	return ret;
}

static int trigger_dev_set_holdoff_us(struct trigger_dev *tdev, u32 holdoff_us)
{
	unsigned long flags;

	if (holdoff_us > TRIGGER_DEV_HOLDOFF_MAX_US)
		return -EINVAL;

	mutex_lock(&tdev->config_mutex);
	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	WRITE_ONCE(tdev->holdoff_us, holdoff_us);
	tdev->delay_pending = false;
	tdev->has_last_trigger = false;
	tdev->last_trigger_ns = 0;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
	mutex_unlock(&tdev->config_mutex);
	return 0;
}

static int trigger_dev_set_trigger_delay_us(struct trigger_dev *tdev, u32 delay_us)
{
	unsigned long flags;

	if (delay_us > TRIGGER_DEV_DELAY_MAX_US)
		return -EINVAL;

	mutex_lock(&tdev->config_mutex);
	hrtimer_cancel(&tdev->delay_timer);
	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	WRITE_ONCE(tdev->trigger_delay_us, delay_us);
	tdev->delay_pending = false;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
	mutex_unlock(&tdev->config_mutex);
	return 0;
}

static int trigger_dev_set_line_inverter(struct trigger_dev *tdev, bool invert)
{
	unsigned long flags;
	int val;

	mutex_lock(&tdev->config_mutex);
	if (invert == READ_ONCE(tdev->line_inverter)) {
		mutex_unlock(&tdev->config_mutex);
		return 0;
	}

	disable_irq(tdev->irq);
	hrtimer_cancel(&tdev->debounce_timer);
	hrtimer_cancel(&tdev->level_timer);
	hrtimer_cancel(&tdev->delay_timer);
	cancel_delayed_work_sync(&tdev->debounce_work);

	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	tdev->has_last_trigger = false;
	tdev->last_trigger_ns = 0;
	tdev->delay_pending = false;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);

	WRITE_ONCE(tdev->line_inverter, invert);
	trigger_dev_refresh_pressed_state(tdev);
	val = trigger_dev_read_logic_cansleep(tdev);
	if (val >= 0)
		trigger_dev_record_line_event(tdev, !!val);

	if (READ_ONCE(tdev->enabled) &&
	    READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_EDGE) {
		raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
		if (trigger_dev_is_level_mode(READ_ONCE(tdev->trigger_activation)) &&
		    trigger_dev_level_matches(READ_ONCE(tdev->trigger_activation), tdev->debounced_active)) {
			trigger_dev_try_enqueue_trigger(tdev);
			trigger_dev_sync_level_timer_locked(tdev);
		}
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
	}

	enable_irq(tdev->irq);
	mutex_unlock(&tdev->config_mutex);
	return 0;
}

static int trigger_dev_set_activation(struct trigger_dev *tdev,
				      enum trigger_dev_activation act)
{
	unsigned long flags;

	mutex_lock(&tdev->config_mutex);
	if (act == READ_ONCE(tdev->trigger_activation)) {
		mutex_unlock(&tdev->config_mutex);
		return 0;
	}

	disable_irq(tdev->irq);
	hrtimer_cancel(&tdev->debounce_timer);
	hrtimer_cancel(&tdev->level_timer);
	hrtimer_cancel(&tdev->delay_timer);
	cancel_delayed_work_sync(&tdev->debounce_work);

	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	tdev->has_last_trigger = false;
	tdev->last_trigger_ns = 0;
	tdev->delay_pending = false;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);

	WRITE_ONCE(tdev->trigger_activation, act);
	trigger_dev_refresh_pressed_state(tdev);

	if (READ_ONCE(tdev->enabled) &&
	    READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_EDGE &&
	    trigger_dev_is_level_mode(act)) {
		raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
		if (trigger_dev_level_matches(act, tdev->debounced_active)) {
			trigger_dev_try_enqueue_trigger(tdev);
			trigger_dev_sync_level_timer_locked(tdev);
		}
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
	}

	enable_irq(tdev->irq);
	mutex_unlock(&tdev->config_mutex);
	return 0;
}

static int trigger_dev_set_enabled(struct trigger_dev *tdev, bool enable)
{
	int pending;
	int ret = 0;

	/* Serialize the complete IRQ/work transition; workers take gate_mutex only. */
	mutex_lock(&tdev->config_mutex);
	if (enable == READ_ONCE(tdev->enabled)) {
		mutex_unlock(&tdev->config_mutex);
		return 0;
	}

	if (!enable) {
		mutex_lock(&tdev->gate_mutex);
		WRITE_ONCE(tdev->enabled, false);
		mutex_unlock(&tdev->gate_mutex);

		/* Keep IRQs live to avoid core resend; disabled edges are counted. */
		synchronize_irq(tdev->irq);
		hrtimer_cancel(&tdev->debounce_timer);
		hrtimer_cancel(&tdev->level_timer);
		hrtimer_cancel(&tdev->delay_timer);
		cancel_delayed_work_sync(&tdev->debounce_work);
		cancel_work_sync(&tdev->trigger_work);
		{
			unsigned long flags;

			raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
			tdev->delay_pending = false;
			raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		}

		mutex_lock(&tdev->gate_mutex);
		pending = atomic_xchg(&tdev->trigger_pending, 0);
		if (pending > 0) {
			atomic64_add(pending, &tdev->trigger_suppressed_count);
			atomic64_add(pending, &tdev->gate_pending_dropped);
		}
		mutex_unlock(&tdev->gate_mutex);

		if (tdev->output_gpiod)
			gpiod_set_value_cansleep(tdev->output_gpiod, 0);

		if (tdev->pressed) {
			tdev->pressed = false;
			input_report_key(tdev->input, tdev->key_code, 0);
			input_sync(tdev->input);
		}
	} else {
		ret = trigger_dev_refresh_pressed_state(tdev);
		if (ret) {
			mutex_unlock(&tdev->config_mutex);
			return ret;
		}

		{
			unsigned long flags;

			raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
			tdev->has_last_trigger = false;
			tdev->last_trigger_ns = 0;
			tdev->delay_pending = false;
			raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		}

		mutex_lock(&tdev->gate_mutex);
		atomic_set(&tdev->trigger_pending, 0);
		WRITE_ONCE(tdev->enabled, true);
		mutex_unlock(&tdev->gate_mutex);

		if (READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_EDGE &&
		    trigger_dev_is_level_mode(READ_ONCE(tdev->trigger_activation))) {
			unsigned long flags;

			raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
			if (trigger_dev_level_matches(READ_ONCE(tdev->trigger_activation), tdev->debounced_active)) {
				trigger_dev_try_enqueue_trigger(tdev);
				trigger_dev_sync_level_timer_locked(tdev);
			}
			raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		}
	}

	mutex_unlock(&tdev->config_mutex);
	return 0;
}

/* Direct GPIO pulse (FSIN): count and interval configurable per external trigger */
static int trigger_dev_pulse_output(struct trigger_dev *tdev)
{
	u32 pulse_us, count, interval_us;
	int i;

	if (!tdev->output_gpiod)
		return -ENODEV;

	mutex_lock(&tdev->mode_mutex);
	pulse_us = tdev->output_pulse_us ? : TRIGGER_OUTPUT_PULSE_US_DEFAULT;
	count = tdev->output_pulse_count ? : TRIGGER_OUTPUT_PULSE_COUNT_DEFAULT;
	interval_us = tdev->output_pulse_interval_us;
	mutex_unlock(&tdev->mode_mutex);

	/*
	 * For ACTIVE_LOW (normally high, pull low on trigger):
	 * gpiod 1 = physical low, 0 = physical high.
	 * Pulse: 1 -> hold -> 0.
	 */
	for (i = 0; i < count; i++) {
		if (i > 0 && interval_us)
			usleep_range(interval_us, interval_us + 100);

		gpiod_set_value_cansleep(tdev->output_gpiod, 1);
		usleep_range(pulse_us, pulse_us + 20);
		gpiod_set_value_cansleep(tdev->output_gpiod, 0);
	}

	return 0;
}

static int trigger_dev_write_once(struct trigger_dev *tdev)
{
	struct file *filp;
	loff_t pos = 0;
	ssize_t ret;

	if (!tdev->trigger_path || !tdev->trigger_payload)
		return -EINVAL;

	filp = filp_open(tdev->trigger_path, O_WRONLY, 0);
	if (IS_ERR(filp) && PTR_ERR(filp) == -ENOENT && tdev->num_trigger_paths > 1) {
		unsigned int i;

		for (i = 0; i < tdev->num_trigger_paths; i++) {
			if (!tdev->trigger_paths[i] ||
			    tdev->trigger_paths[i] == tdev->trigger_path)
				continue;
			filp = filp_open(tdev->trigger_paths[i], O_WRONLY, 0);
			if (!IS_ERR(filp)) {
				tdev->trigger_path = tdev->trigger_paths[i];
				dev_info(tdev->dev, "resolved trigger_path=%s\n",
					 tdev->trigger_path);
				break;
			}
		}
	}
	if (IS_ERR(filp))
		return PTR_ERR(filp);

	ret = kernel_write(filp, tdev->trigger_payload,
			   tdev->trigger_payload_len, &pos);
	filp_close(filp, NULL);

	if (ret < 0)
		return (int)ret;
	if (ret != tdev->trigger_payload_len)
		return -EIO;

	return 0;
}

static bool trigger_dev_has_result_leds(struct trigger_dev *tdev)
{
	return tdev->ok_led_gpiod || tdev->ng_led_gpiod;
}

/* led_mutex held */
static void trigger_dev_leds_off_locked(struct trigger_dev *tdev)
{
	if (tdev->ok_led_gpiod)
		gpiod_set_value_cansleep(tdev->ok_led_gpiod, 0);
	if (tdev->ng_led_gpiod)
		gpiod_set_value_cansleep(tdev->ng_led_gpiod, 0);
	tdev->result_led = TRIGGER_DEV_RESULT_NONE;
}

/* led_mutex held */
static void trigger_dev_leds_set_ok_locked(struct trigger_dev *tdev)
{
	if (tdev->ng_led_gpiod)
		gpiod_set_value_cansleep(tdev->ng_led_gpiod, 0);
	if (tdev->ok_led_gpiod)
		gpiod_set_value_cansleep(tdev->ok_led_gpiod, 1);
	tdev->result_led = TRIGGER_DEV_RESULT_OK;
}

/* led_mutex held */
static void trigger_dev_leds_set_ng_locked(struct trigger_dev *tdev)
{
	if (tdev->ok_led_gpiod)
		gpiod_set_value_cansleep(tdev->ok_led_gpiod, 0);
	if (tdev->ng_led_gpiod)
		gpiod_set_value_cansleep(tdev->ng_led_gpiod, 1);
	tdev->result_led = TRIGGER_DEV_RESULT_NG;
}

static void trigger_dev_trigger_work(struct work_struct *work)
{
	struct trigger_dev *tdev =
		container_of(work, struct trigger_dev, trigger_work);
	bool use_gpio;
	int pending_left;
	u64 t0, dt_us;
	s64 seq;
	int ret;

	/* Drain pending triggers (presses); serialize actions with gate-off. */
	for (;;) {
		mutex_lock(&tdev->gate_mutex);
		if (!READ_ONCE(tdev->enabled)) {
			pending_left = atomic_xchg(&tdev->trigger_pending, 0);
			if (pending_left > 0) {
				atomic64_add(pending_left,
					     &tdev->trigger_suppressed_count);
				atomic64_add(pending_left,
					     &tdev->gate_pending_dropped);
			}
			mutex_unlock(&tdev->gate_mutex);
			break;
		}
		if (atomic_dec_if_positive(&tdev->trigger_pending) < 0) {
			mutex_unlock(&tdev->gate_mutex);
			break;
		}
		mutex_lock(&tdev->led_mutex);
		if (tdev->result_led_enable)
			trigger_dev_leds_off_locked(tdev);
		mutex_unlock(&tdev->led_mutex);

		t0 = ktime_get_ns();
		mutex_lock(&tdev->mode_mutex);
		use_gpio = tdev->mode_use_gpio && tdev->output_gpiod;
		mutex_unlock(&tdev->mode_mutex);

		atomic64_inc(&tdev->trigger_started_count);

		if (use_gpio)
			ret = trigger_dev_pulse_output(tdev);
		else if (tdev->trigger_path)
			ret = trigger_dev_write_once(tdev);
		else
			ret = -ENODEV;

		if (ret) {
			atomic64_inc(&tdev->trigger_fail_count);
			dev_err(tdev->dev, "trigger failed: %s ret=%d\n",
				use_gpio ? "gpio" : "sysfs", ret);
		} else {
			atomic64_inc(&tdev->trigger_ok_count);
		}

		seq = atomic64_read(&tdev->trigger_ok_count) +
		      atomic64_read(&tdev->trigger_fail_count);
		pending_left = atomic_read(&tdev->trigger_pending);
		dt_us = div_u64(ktime_get_ns() - t0, 1000);
		dev_info(tdev->dev,
			 "触发处理 seq=%lld mode=%s ret=%d cost=%lluus pending=%d irq_total=%lld ok=%lld fail=%lld\n",
			 seq,
			 use_gpio ? "gpio" : "sysfs",
			 ret,
			 dt_us,
			 pending_left,
			 atomic64_read(&tdev->irq_count),
			 atomic64_read(&tdev->trigger_ok_count),
			 atomic64_read(&tdev->trigger_fail_count));
		mutex_unlock(&tdev->gate_mutex);
	}
}

static bool trigger_dev_try_enqueue_trigger(struct trigger_dev *tdev)
{
	unsigned long flags;
	u64 now_ns;
	u64 holdoff_ns;
	u32 holdoff_us;
	u32 delay_us;
	int pending;

	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	holdoff_us = READ_ONCE(tdev->holdoff_us);
	delay_us = READ_ONCE(tdev->trigger_delay_us);
	now_ns = ktime_get_ns();
	holdoff_ns = (u64)holdoff_us * 1000ULL;
	if (holdoff_us > 0 && tdev->has_last_trigger &&
	    now_ns >= tdev->last_trigger_ns &&
	    (now_ns - tdev->last_trigger_ns) < holdoff_ns) {
		raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		atomic64_inc(&tdev->holdoff_dropped_count);
		return false;
	}
	if (delay_us > 0) {
		if (tdev->delay_pending) {
			raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
			atomic64_inc(&tdev->trigger_suppressed_count);
			return false;
		}
		tdev->last_trigger_ns = now_ns;
		tdev->has_last_trigger = true;
		tdev->delay_pending = true;
		hrtimer_start(&tdev->delay_timer,
			      ns_to_ktime((u64)delay_us * 1000ULL),
			      HRTIMER_MODE_REL_HARD);
		raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		return true;
	}
	tdev->last_trigger_ns = now_ns;
	tdev->has_last_trigger = true;
	pending = atomic_inc_return(&tdev->trigger_pending);
	if ((u32)pending > tdev->max_pending)
		tdev->max_pending = pending;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);

	schedule_work(&tdev->trigger_work);
	if (pending > 1)
		dev_warn(tdev->dev, "触发排队中 pending=%d\n", pending);
	return true;
}

static enum hrtimer_restart trigger_dev_delay_hrtimer_cb(struct hrtimer *timer)
{
	struct trigger_dev *tdev =
		container_of(timer, struct trigger_dev, delay_timer);
	unsigned long flags;
	int pending;

	raw_spin_lock_irqsave(&tdev->holdoff_lock, flags);
	if (!tdev->delay_pending) {
		raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		return HRTIMER_NORESTART;
	}
	tdev->delay_pending = false;
	if (!READ_ONCE(tdev->enabled)) {
		raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);
		atomic64_inc(&tdev->trigger_suppressed_count);
		atomic64_inc(&tdev->gate_pending_dropped);
		return HRTIMER_NORESTART;
	}
	pending = atomic_inc_return(&tdev->trigger_pending);
	if ((u32)pending > tdev->max_pending)
		tdev->max_pending = pending;
	raw_spin_unlock_irqrestore(&tdev->holdoff_lock, flags);

	schedule_work(&tdev->trigger_work);
	if (pending > 1)
		dev_warn(tdev->dev, "触发排队中 pending=%d\n", pending);
	return HRTIMER_NORESTART;
}

static enum hrtimer_restart trigger_dev_level_hrtimer_cb(struct hrtimer *timer)
{
	struct trigger_dev *tdev =
		container_of(timer, struct trigger_dev, level_timer);
	unsigned long flags;
	enum trigger_dev_activation act;
	u32 interval_us;

	raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
	act = READ_ONCE(tdev->trigger_activation);
	if (!READ_ONCE(tdev->enabled) ||
	    READ_ONCE(tdev->input_mode) != TRIGGER_DEV_INPUT_MODE_EDGE ||
	    !trigger_dev_is_level_mode(act) ||
	    !trigger_dev_level_matches(act, tdev->debounced_active)) {
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		return HRTIMER_NORESTART;
	}
	if (atomic_read(&tdev->trigger_pending) == 0 && !READ_ONCE(tdev->delay_pending))
		trigger_dev_try_enqueue_trigger(tdev);
	raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);

	interval_us = trigger_dev_effective_level_interval_us(tdev);
	hrtimer_forward_now(timer, ns_to_ktime((u64)interval_us * 1000ULL));
	return HRTIMER_RESTART;
}

static void trigger_dev_handle_state(struct trigger_dev *tdev, bool pressed_now)
{
	if (!READ_ONCE(tdev->enabled))
		return;

	if (pressed_now == tdev->pressed)
		return;

	tdev->pressed = pressed_now;

	if (pressed_now) {
		dev_info(tdev->dev, ANSI_RED "down" ANSI_RESET "\n");
		input_report_key(tdev->input, tdev->key_code, 1);
		input_sync(tdev->input);

		trigger_dev_try_enqueue_trigger(tdev);
	} else {
		dev_info(tdev->dev, "up\n");
		input_report_key(tdev->input, tdev->key_code, 0);
		input_sync(tdev->input);
	}
}

static void trigger_dev_debounce_work(struct work_struct *work)
{
	struct trigger_dev *tdev =
		container_of(to_delayed_work(work), struct trigger_dev, debounce_work);
	unsigned long flags;
	bool active;
	int val;

	mutex_lock(&tdev->gate_mutex);
	if (!READ_ONCE(tdev->enabled)) {
		mutex_unlock(&tdev->gate_mutex);
		return;
	}
	val = trigger_dev_read_logic_cansleep(tdev);
	if (val < 0) {
		dev_err(tdev->dev, "failed to read input gpio: %d\n", val);
		mutex_unlock(&tdev->gate_mutex);
		return;
	}
	if (gpiod_cansleep(tdev->input_gpiod))
		trigger_dev_record_line_event(tdev, !!val);

	if (READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_EDGE) {
		active = !!val;
		raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
		tdev->debounce_pending = false;
		if (active != tdev->debounced_active) {
			bool old_active = tdev->debounced_active;

			tdev->debounced_active = active;
			if (trigger_dev_transition_triggers(READ_ONCE(tdev->trigger_activation),
							    old_active, active))
				trigger_dev_try_enqueue_trigger(tdev);
			trigger_dev_sync_level_timer_locked(tdev);
		} else {
			atomic64_inc(&tdev->glitch_dropped_count);
		}
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		mutex_unlock(&tdev->gate_mutex);
		return;
	}

	trigger_dev_handle_state(tdev, !!val);
	mutex_unlock(&tdev->gate_mutex);
}

static enum hrtimer_restart trigger_dev_debounce_hrtimer_cb(struct hrtimer *timer)
{
	struct trigger_dev *tdev =
		container_of(timer, struct trigger_dev, debounce_timer);
	unsigned long flags;
	bool raw_active;

	raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
	if (!READ_ONCE(tdev->enabled) || !tdev->debounce_pending) {
		tdev->debounce_pending = false;
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		return HRTIMER_NORESTART;
	}

	if (READ_ONCE(tdev->input_mode) == TRIGGER_DEV_INPUT_MODE_BUTTON) {
		tdev->debounce_pending = false;
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		mod_delayed_work(system_wq, &tdev->debounce_work, 0);
		return HRTIMER_NORESTART;
	}

	raw_active = trigger_dev_read_logic_nolock(tdev) > 0;
	tdev->debounce_pending = false;
	if (raw_active == tdev->debounce_target &&
	    raw_active != tdev->debounced_active) {
		bool old_active = tdev->debounced_active;

		tdev->debounced_active = raw_active;
		if (trigger_dev_transition_triggers(READ_ONCE(tdev->trigger_activation),
						    old_active, raw_active))
			trigger_dev_try_enqueue_trigger(tdev);
		trigger_dev_sync_level_timer_locked(tdev);
	} else {
		atomic64_inc(&tdev->glitch_dropped_count);
	}
	raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);

	return HRTIMER_NORESTART;
}

static irqreturn_t trigger_dev_irq(int irq, void *dev_id)
{
	struct trigger_dev *tdev = dev_id;
	enum trigger_dev_input_mode input_mode = READ_ONCE(tdev->input_mode);
	u32 debounce_us = READ_ONCE(tdev->debounce_us);
	unsigned long flags;
	bool cansleep = gpiod_cansleep(tdev->input_gpiod);
	int raw_val = -1;
	bool raw_active;

	tdev->last_irq_ns = ktime_get_ns();
	atomic64_inc(&tdev->irq_count);
	if (!cansleep) {
		raw_val = trigger_dev_read_logic_nolock(tdev);
		if (raw_val >= 0)
			trigger_dev_record_line_event(tdev, !!raw_val);
	}

	if (!READ_ONCE(tdev->enabled)) {
		atomic64_inc(&tdev->trigger_suppressed_count);
		atomic64_inc(&tdev->gate_irq_count);
		return IRQ_HANDLED;
	}

	if (input_mode == TRIGGER_DEV_INPUT_MODE_EDGE) {
		if (debounce_us == 0) {
			enum trigger_dev_activation act = READ_ONCE(tdev->trigger_activation);
			bool old_active;

			if (cansleep) {
				mod_delayed_work(system_wq, &tdev->debounce_work, 0);
				return IRQ_HANDLED;
			}
			if (raw_val < 0)
				return IRQ_HANDLED;
			raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
			old_active = tdev->debounced_active;
			raw_active = raw_val > 0;
			tdev->debounced_active = raw_active;
			if (raw_active != old_active) {
				if (trigger_dev_transition_triggers(act, old_active, raw_active))
					trigger_dev_try_enqueue_trigger(tdev);
			} else if ((act == TRIGGER_DEV_ACT_RISING_EDGE && !old_active) ||
				   (act == TRIGGER_DEV_ACT_FALLING_EDGE && old_active) ||
				   act == TRIGGER_DEV_ACT_ANY_EDGE) {
				trigger_dev_try_enqueue_trigger(tdev);
			}
			trigger_dev_sync_level_timer_locked(tdev);
			raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
			return IRQ_HANDLED;
		}

		if (gpiod_cansleep(tdev->input_gpiod)) {
			mod_delayed_work(system_wq, &tdev->debounce_work,
					 usecs_to_jiffies(debounce_us));
			return IRQ_HANDLED;
		}

		raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
		raw_active = trigger_dev_read_logic_nolock(tdev) > 0;
		if (raw_active != tdev->debounced_active) {
			tdev->debounce_target = raw_active;
			tdev->debounce_pending = true;
			hrtimer_start(&tdev->debounce_timer,
				      ns_to_ktime((u64)debounce_us * 1000ULL),
				      HRTIMER_MODE_REL_HARD);
		} else if (tdev->debounce_pending) {
			hrtimer_try_to_cancel(&tdev->debounce_timer);
			tdev->debounce_pending = false;
			atomic64_inc(&tdev->glitch_dropped_count);
		}
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
		return IRQ_HANDLED;
	}

	if (debounce_us == 0) {
		mod_delayed_work(system_wq, &tdev->debounce_work, 0);
	} else if (gpiod_cansleep(tdev->input_gpiod)) {
		mod_delayed_work(system_wq, &tdev->debounce_work,
				 usecs_to_jiffies(debounce_us));
	} else {
		raw_spin_lock_irqsave(&tdev->debounce_lock, flags);
		tdev->debounce_pending = true;
		hrtimer_start(&tdev->debounce_timer,
			      ns_to_ktime((u64)debounce_us * 1000ULL),
			      HRTIMER_MODE_REL_HARD);
		raw_spin_unlock_irqrestore(&tdev->debounce_lock, flags);
	}
	return IRQ_HANDLED;
}

static int trigger_dev_parse_dt(struct device *dev, struct trigger_dev *tdev)
{
	const char *path;
	const char *value;
	const char *attr;
	const char *input_mode;
	u32 bus, addr;
	int ret;

	/* Optional: input key code (defaults to KEY_CAMERA) */
	tdev->key_code = KEY_CAMERA;
	device_property_read_u32(dev, "linux,code", &tdev->key_code);

	/* Debounce (us). Prefer debounce-us, fallback to debounce-ms * 1000. */
	tdev->debounce_us = 0;
	if (!device_property_read_u32(dev, "debounce-us", &tdev->debounce_us)) {
		if (tdev->debounce_us > TRIGGER_DEV_DEBOUNCE_MAX_US)
			tdev->debounce_us = TRIGGER_DEV_DEBOUNCE_MAX_US;
	} else if (!device_property_read_u32(dev, "debounce-ms", &tdev->debounce_ms)) {
		if (tdev->debounce_ms > TRIGGER_DEV_DEBOUNCE_MAX_US / 1000U)
			tdev->debounce_us = TRIGGER_DEV_DEBOUNCE_MAX_US;
		else
			tdev->debounce_us = tdev->debounce_ms * 1000U;
	}
	tdev->debounce_ms = tdev->debounce_us / 1000U;

	tdev->line_inverter = device_property_read_bool(dev, "line-inverter");
	tdev->trigger_activation = TRIGGER_DEV_ACT_RISING_EDGE;
	tdev->level_interval_us = TRIGGER_DEV_LEVEL_INTERVAL_DEFAULT_US;
	tdev->trigger_delay_us = 0;
	if (!device_property_read_u32(dev, "trigger-delay-us", &tdev->trigger_delay_us)) {
		if (tdev->trigger_delay_us > TRIGGER_DEV_DELAY_MAX_US)
			tdev->trigger_delay_us = TRIGGER_DEV_DELAY_MAX_US;
	}

	/* Post-trigger holdoff (us), default 0 (disabled). */
	tdev->holdoff_us = 0;
	if (!device_property_read_u32(dev, "holdoff-us", &tdev->holdoff_us)) {
		if (tdev->holdoff_us > TRIGGER_DEV_HOLDOFF_MAX_US)
			tdev->holdoff_us = TRIGGER_DEV_HOLDOFF_MAX_US;
	}

	tdev->input_mode = TRIGGER_DEV_INPUT_MODE_EDGE;
	input_mode = "edge";
	ret = device_property_read_string(dev, "trigger-input-mode", &input_mode);
	if (!ret) {
		ret = trigger_dev_parse_input_mode(input_mode, &tdev->input_mode);
		if (ret)
			return ret;
	}

	/*
	 * trigger-output-gpios: 直连 GPIO 脉冲(Mode A)，如相机触发脚。
	 * 使用此模式时，确保该输出 GPIO 没有被其它节点占用。
	 */
	tdev->output_gpiod = devm_gpiod_get_optional(dev, "output", GPIOD_OUT_LOW);
	if (IS_ERR(tdev->output_gpiod))
		return PTR_ERR(tdev->output_gpiod);

	tdev->ok_led_gpiod = devm_gpiod_get_optional(dev, "ok-led", GPIOD_OUT_LOW);
	if (IS_ERR(tdev->ok_led_gpiod))
		return PTR_ERR(tdev->ok_led_gpiod);
	tdev->ng_led_gpiod = devm_gpiod_get_optional(dev, "ng-led", GPIOD_OUT_LOW);
	if (IS_ERR(tdev->ng_led_gpiod))
		return PTR_ERR(tdev->ng_led_gpiod);

	/* trigger-output-pulse-us: 脉冲宽度(us)，默认 50 */
	device_property_read_u32(dev, "trigger-output-pulse-us",
				 &tdev->output_pulse_us);
	/* trigger-output-pulse-count: 每次触发的脉冲个数，默认 1 */
	device_property_read_u32(dev, "trigger-output-pulse-count",
				&tdev->output_pulse_count);
	/* trigger-output-pulse-interval-us: 多脉冲间隔(us)，0=无间隔 */
	device_property_read_u32(dev, "trigger-output-pulse-interval-us",
				&tdev->output_pulse_interval_us);

	/*
	 * trigger-path: sysfs write (Mode B). Parse when provided.
	 * - preferred: trigger-path = "/sys/..."
	 * - fallback: trigger-i2c-bus + trigger-i2c-addr (+ optional trigger-attr)
	 */
	ret = device_property_string_array_count(dev, "trigger-paths");
	if (ret > 0) {
		const char **raw_paths;
		int cnt = ret, i;

		raw_paths = devm_kcalloc(dev, cnt, sizeof(*raw_paths), GFP_KERNEL);
		tdev->trigger_paths = devm_kcalloc(dev, cnt, sizeof(*tdev->trigger_paths), GFP_KERNEL);
		if (!raw_paths || !tdev->trigger_paths)
			return -ENOMEM;
		ret = device_property_read_string_array(dev, "trigger-paths", raw_paths, cnt);
		if (ret < 0)
			return ret;
		for (i = 0; i < cnt; i++) {
			tdev->trigger_paths[i] = devm_kstrdup(dev, raw_paths[i], GFP_KERNEL);
			if (!tdev->trigger_paths[i])
				return -ENOMEM;
		}
		tdev->num_trigger_paths = cnt;
		tdev->trigger_path = tdev->trigger_paths[0];
	} else if (!device_property_read_string(dev, "trigger-path", &path)) {
		tdev->trigger_path = devm_kstrdup(dev, path, GFP_KERNEL);
		if (!tdev->trigger_path)
			return -ENOMEM;
	} else if (!tdev->output_gpiod) {
		if (device_property_read_u32(dev, "trigger-i2c-bus", &bus) ||
		    device_property_read_u32(dev, "trigger-i2c-addr", &addr))
			return -EINVAL;

		attr = "trigger";
		device_property_read_string(dev, "trigger-attr", &attr);

		tdev->trigger_path = devm_kasprintf(dev, GFP_KERNEL,
						    "/sys/bus/i2c/devices/%u-%04x/%s",
						    bus, addr, attr);
		if (!tdev->trigger_path)
			return -ENOMEM;
	}

	if (tdev->trigger_path) {
		value = "1";
		device_property_read_string(dev, "trigger-value", &value);
		tdev->trigger_payload = devm_kasprintf(dev, GFP_KERNEL, "%s\n", value);
		if (!tdev->trigger_payload)
			return -ENOMEM;
		tdev->trigger_payload_len = strlen(tdev->trigger_payload);
	}

	/* Need at least one trigger action */
	if (!tdev->output_gpiod && !tdev->trigger_path)
		return -EINVAL;

	/* Default mode: prefer gpio when both configured */
	tdev->mode_use_gpio = tdev->output_gpiod;

	return 0;
}

static int trigger_dev_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct trigger_dev *tdev;
	int irq;
	int ret;
	int gpio;
	bool active_low;
	int gpiod_err;

	tdev = devm_kzalloc(dev, sizeof(*tdev), GFP_KERNEL);
	if (!tdev)
		return -ENOMEM;

	tdev->dev = dev;
	platform_set_drvdata(pdev, tdev);
	mutex_init(&tdev->mode_mutex);
	mutex_init(&tdev->led_mutex);
	WRITE_ONCE(tdev->enabled, true);

	/*
	 * Primary DT property: input-gpios (con_id = "input")
	 * Compatibility with common tutorials: button-gpios (con_id = "button")
	 */
	tdev->input_gpiod = devm_gpiod_get(dev, "input", GPIOD_IN);
	if (IS_ERR(tdev->input_gpiod)) {
		gpiod_err = PTR_ERR(tdev->input_gpiod);
		if (gpiod_err == -ENOENT)
			tdev->input_gpiod = devm_gpiod_get(dev, "button", GPIOD_IN);
	}
	if (IS_ERR(tdev->input_gpiod)) {
		gpiod_err = PTR_ERR(tdev->input_gpiod);
		if (gpiod_err == -EBUSY)
			dev_err(dev, "input gpio is busy (already in use). Please choose a free GPIO in DT.\n");
		return dev_err_probe(dev, gpiod_err, "failed to get input gpio (input-gpios/button-gpios)\n");
	}

	ret = trigger_dev_parse_dt(dev, tdev);
	if (ret)
		return dev_err_probe(dev, ret, "invalid DT properties\n");

	tdev->input = devm_input_allocate_device(dev);
	if (!tdev->input)
		return -ENOMEM;

	tdev->input->name = TRIGGER_DEV_MODNAME;
	tdev->input->id.bustype = BUS_HOST;

	input_set_capability(tdev->input, EV_KEY, tdev->key_code);
	input_set_drvdata(tdev->input, tdev);

	raw_spin_lock_init(&tdev->debounce_lock);
	raw_spin_lock_init(&tdev->holdoff_lock);
	raw_spin_lock_init(&tdev->event_lock);
	tdev->event_ring = devm_kcalloc(dev, TRIGGER_DEV_EVENT_RING_SIZE,
					sizeof(*tdev->event_ring), GFP_KERNEL);
	if (!tdev->event_ring)
		return -ENOMEM;
	tdev->event_last_level = -1;
	hrtimer_init(&tdev->debounce_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	tdev->debounce_timer.function = trigger_dev_debounce_hrtimer_cb;
	hrtimer_init(&tdev->delay_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	tdev->delay_timer.function = trigger_dev_delay_hrtimer_cb;
	hrtimer_init(&tdev->level_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	tdev->level_timer.function = trigger_dev_level_hrtimer_cb;
	INIT_DELAYED_WORK(&tdev->debounce_work, trigger_dev_debounce_work);
	INIT_WORK(&tdev->trigger_work, trigger_dev_trigger_work);
	INIT_WORK(&tdev->line_event_notify_work, trigger_dev_line_event_notify_work);
	mutex_init(&tdev->config_mutex);
	mutex_init(&tdev->gate_mutex);
	tdev->enabled = true;
	atomic_set(&tdev->trigger_pending, 0);
	atomic64_set(&tdev->irq_count, 0);
	atomic64_set(&tdev->trigger_started_count, 0);
	atomic64_set(&tdev->trigger_ok_count, 0);
	atomic64_set(&tdev->trigger_fail_count, 0);
	atomic64_set(&tdev->trigger_suppressed_count, 0);
	atomic64_set(&tdev->gate_pending_dropped, 0);
	atomic64_set(&tdev->gate_irq_count, 0);
	atomic64_set(&tdev->glitch_dropped_count, 0);
	atomic64_set(&tdev->holdoff_dropped_count, 0);
	tdev->has_last_trigger = false;
	tdev->last_trigger_ns = 0;
	tdev->max_pending = 0;
	tdev->last_irq_ns = 0;

	ret = trigger_dev_refresh_pressed_state(tdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read initial gpio state\n");
	tdev->event_last_level = tdev->pressed ? 1 : 0;

	ret = input_register_device(tdev->input);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register input device\n");

	/*
	 * If DT provides interrupts (platform IRQ), prefer it. Otherwise fall
	 * back to GPIO-to-IRQ mapping.
	 */
	irq = platform_get_irq_optional(pdev, 0);
	if (irq < 0)
		irq = gpiod_to_irq(tdev->input_gpiod);
	if (irq < 0)
		return dev_err_probe(dev, irq, "failed to get irq for input gpio\n");
	tdev->irq = irq;

	ret = irq_set_irq_type(tdev->irq,
			       trigger_dev_irq_type_for_config(tdev,
								tdev->input_mode,
								tdev->debounce_us));
	if (ret)
		return dev_err_probe(dev, ret, "failed to configure irq type\n");

	ret = devm_request_any_context_irq(dev, tdev->irq, trigger_dev_irq,
					   0, TRIGGER_DEV_MODNAME, tdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request irq\n");

	gpio = desc_to_gpio(tdev->input_gpiod);
	active_low = gpiod_is_active_low(tdev->input_gpiod);
	dev_info(dev, "ready: gpio=%d irq=%d active_low=%d input_mode=%s debounce_us=%u key_code=%u mode=%s enabled=%d\n",
		 gpio,
		 tdev->irq,
		 active_low,
		 trigger_dev_input_mode_name(tdev->input_mode),
		 tdev->debounce_us,
		 tdev->key_code,
		 tdev->output_gpiod ?
		 "direct-gpio-pulse" : "sysfs-write",
		 READ_ONCE(tdev->enabled));
	if (tdev->input_mode == TRIGGER_DEV_INPUT_MODE_BUTTON &&
	    !tdev->debounce_us)
		dev_warn(dev, "button input mode is selected with debounce-us=0; mechanical keys may still bounce\n");
	if (tdev->output_gpiod)
		dev_info(dev, "  output_gpio=%d pulse_us=%u\n",
			 desc_to_gpio(tdev->output_gpiod),
			 tdev->output_pulse_us ? : TRIGGER_OUTPUT_PULSE_US_DEFAULT);
	else
		dev_info(dev, "  trigger_path=%s payload=%s\n",
			 tdev->trigger_path, tdev->trigger_payload);

	mutex_lock(&tdev->led_mutex);
	tdev->result_led_enable = true;
	tdev->result_led = TRIGGER_DEV_RESULT_NONE;
	trigger_dev_leds_off_locked(tdev);
	mutex_unlock(&tdev->led_mutex);

	if (trigger_dev_has_result_leds(tdev)) {
		if (tdev->ok_led_gpiod)
			dev_info(dev, "  ok_led_gpio=%d\n",
				 desc_to_gpio(tdev->ok_led_gpiod));
		if (tdev->ng_led_gpiod)
			dev_info(dev, "  ng_led_gpio=%d\n",
				 desc_to_gpio(tdev->ng_led_gpiod));
	}

	return 0;
}

/* Sysfs: input_mode (button|edge) */
static ssize_t input_mode_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n",
			  trigger_dev_input_mode_name(READ_ONCE(tdev->input_mode)));
}

static ssize_t input_mode_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	enum trigger_dev_input_mode mode;
	int ret;

	ret = trigger_dev_parse_input_mode(buf, &mode);
	if (ret)
		return ret;

	if (mode == READ_ONCE(tdev->input_mode))
		return count;

	ret = trigger_dev_set_input_mode(tdev, mode);
	if (ret)
		return ret;

	dev_info(dev, "input mode switched to %s\n",
		 trigger_dev_input_mode_name(mode));
	if (mode == TRIGGER_DEV_INPUT_MODE_BUTTON && !READ_ONCE(tdev->debounce_us))
		dev_warn(dev, "button input mode is selected with debounce-us=0; mechanical keys may still bounce\n");

	return count;
}
static DEVICE_ATTR_RW(input_mode);

/* Sysfs: enable (0=屏蔽外部触发并清空 pending, 1=允许外部触发) */
static ssize_t enable_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(tdev->enabled));
}

static ssize_t enable_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	bool enabled;
	int ret;

	ret = kstrtobool(buf, &enabled);
	if (ret)
		return ret;

	ret = trigger_dev_set_enabled(tdev, enabled);
	if (ret)
		return ret;

	dev_info(dev, "external trigger %s\n", enabled ? "enabled" : "disabled");
	return count;
}
static DEVICE_ATTR_RW(enable);

/* Sysfs: mode (gpio|sysfs) */
static ssize_t mode_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", tdev->mode_use_gpio ? "gpio" : "sysfs");
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	bool use_gpio;
	bool can_switch = tdev->output_gpiod && tdev->trigger_path;

	if (!can_switch)
		return -EOPNOTSUPP;

	if (sysfs_streq(buf, "gpio"))
		use_gpio = true;
	else if (sysfs_streq(buf, "sysfs"))
		use_gpio = false;
	else
		return -EINVAL;

	mutex_lock(&tdev->mode_mutex);
	tdev->mode_use_gpio = use_gpio;
	mutex_unlock(&tdev->mode_mutex);

	return count;
}
static DEVICE_ATTR_RW(mode);

/* Sysfs: pulse_count (Mode A only) */
static ssize_t pulse_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;

	mutex_lock(&tdev->mode_mutex);
	v = tdev->output_pulse_count ? : TRIGGER_OUTPUT_PULSE_COUNT_DEFAULT;
	mutex_unlock(&tdev->mode_mutex);

	return sysfs_emit(buf, "%u\n", v);
}

static ssize_t pulse_count_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;
	int ret;

	if (!tdev->output_gpiod)
		return -ENODEV;

	ret = kstrtou32(buf, 0, &v);
	if (ret || v == 0 || v > 255)
		return -EINVAL;

	mutex_lock(&tdev->mode_mutex);
	tdev->output_pulse_count = v;
	mutex_unlock(&tdev->mode_mutex);

	return count;
}
static DEVICE_ATTR_RW(pulse_count);

/* Sysfs: pulse_interval_us (Mode A only) */
static ssize_t pulse_interval_us_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", tdev->output_pulse_interval_us);
}

static ssize_t pulse_interval_us_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;
	int ret;

	if (!tdev->output_gpiod)
		return -ENODEV;

	ret = kstrtou32(buf, 0, &v);
	if (ret)
		return -EINVAL;

	mutex_lock(&tdev->mode_mutex);
	tdev->output_pulse_interval_us = v;
	mutex_unlock(&tdev->mode_mutex);

	return count;
}
static DEVICE_ATTR_RW(pulse_interval_us);

static const char *trigger_dev_result_name(enum trigger_dev_result_led r)
{
	switch (r) {
	case TRIGGER_DEV_RESULT_OK:
		return "ok";
	case TRIGGER_DEV_RESULT_NG:
		return "ng";
	default:
		return "none";
	}
}

/* Sysfs: result (ok|ng|off), read: ok|ng|none */
static ssize_t result_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	const char *name;

	if (!trigger_dev_has_result_leds(tdev))
		return -ENODEV;

	mutex_lock(&tdev->led_mutex);
	name = trigger_dev_result_name(tdev->result_led);
	mutex_unlock(&tdev->led_mutex);

	return sysfs_emit(buf, "%s\n", name);
}

static ssize_t result_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	if (!trigger_dev_has_result_leds(tdev))
		return -ENODEV;

	mutex_lock(&tdev->led_mutex);
	if (!tdev->result_led_enable) {
		mutex_unlock(&tdev->led_mutex);
		return count;
	}

	if (sysfs_streq(buf, "ok")) {
		trigger_dev_leds_set_ok_locked(tdev);
	} else if (sysfs_streq(buf, "ng")) {
		trigger_dev_leds_set_ng_locked(tdev);
	} else if (sysfs_streq(buf, "off")) {
		trigger_dev_leds_off_locked(tdev);
	} else {
		mutex_unlock(&tdev->led_mutex);
		return -EINVAL;
	}
	mutex_unlock(&tdev->led_mutex);

	return count;
}
static DEVICE_ATTR_RW(result);

/* Sysfs: result_led_enable (0=驱动不操作结果灯并灭灯, 1=正常) */
static ssize_t result_led_enable_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	int en;

	if (!trigger_dev_has_result_leds(tdev))
		return -ENODEV;

	mutex_lock(&tdev->led_mutex);
	en = tdev->result_led_enable;
	mutex_unlock(&tdev->led_mutex);

	return sysfs_emit(buf, "%d\n", en);
}

static ssize_t result_led_enable_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	bool v;
	int ret;

	if (!trigger_dev_has_result_leds(tdev))
		return -ENODEV;

	ret = kstrtobool(buf, &v);
	if (ret)
		return ret;

	mutex_lock(&tdev->led_mutex);
	if (!v) {
		tdev->result_led_enable = false;
		trigger_dev_leds_off_locked(tdev);
	} else {
		tdev->result_led_enable = true;
	}
	mutex_unlock(&tdev->led_mutex);

	return count;
}
static DEVICE_ATTR_RW(result_led_enable);

/* Sysfs: debounce_us (0..1000000 us) */
static ssize_t debounce_us_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(tdev->debounce_us));
}

static ssize_t debounce_us_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;
	int ret;

	ret = kstrtou32(buf, 10, &v);
	if (ret || v > TRIGGER_DEV_DEBOUNCE_MAX_US)
		return -EINVAL;

	ret = trigger_dev_set_debounce_us(tdev, v);
	if (ret)
		return ret;

	dev_info(dev, "debounce_us updated to %u\n", v);
	return count;
}
static DEVICE_ATTR_RW(debounce_us);

/* Sysfs: holdoff_us (0..10000000 us) */
static ssize_t holdoff_us_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(tdev->holdoff_us));
}

static ssize_t holdoff_us_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;
	int ret;

	ret = kstrtou32(buf, 10, &v);
	if (ret || v > TRIGGER_DEV_HOLDOFF_MAX_US)
		return -EINVAL;

	ret = trigger_dev_set_holdoff_us(tdev, v);
	if (ret)
		return ret;

	dev_info(dev, "holdoff_us updated to %u\n", v);
	return count;
}
static DEVICE_ATTR_RW(holdoff_us);

/* Sysfs: line_inverter (0=normal, 1=inverted logic level) */
static ssize_t line_inverter_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(tdev->line_inverter) ? 1 : 0);
}

static ssize_t line_inverter_store(struct device *dev,
				   struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	bool v;
	int ret;

	ret = kstrtobool(buf, &v);
	if (ret)
		return ret;

	trigger_dev_set_line_inverter(tdev, v);
	dev_info(dev, "line_inverter updated to %d\n", v ? 1 : 0);
	return count;
}
static DEVICE_ATTR_RW(line_inverter);

/* Sysfs: trigger_activation (rising_edge|falling_edge|any_edge|level_high|level_low) */
static ssize_t trigger_activation_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n",
			  trigger_dev_activation_name(READ_ONCE(tdev->trigger_activation)));
}

static ssize_t trigger_activation_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	enum trigger_dev_activation act;
	int ret;

	ret = trigger_dev_parse_activation(buf, &act);
	if (ret)
		return ret;

	trigger_dev_set_activation(tdev, act);
	dev_info(dev, "trigger_activation updated to %s\n",
		 trigger_dev_activation_name(act));
	return count;
}
static DEVICE_ATTR_RW(trigger_activation);

/* Sysfs: trigger_delay_us (0..10000000 us) */
static ssize_t trigger_delay_us_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(tdev->trigger_delay_us));
}

static ssize_t trigger_delay_us_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u32 v;
	int ret;

	ret = kstrtou32(buf, 10, &v);
	if (ret || v > TRIGGER_DEV_DELAY_MAX_US)
		return -EINVAL;

	ret = trigger_dev_set_trigger_delay_us(tdev, v);
	if (ret)
		return ret;

	dev_info(dev, "trigger_delay_us updated to %u\n", v);
	return count;
}
static DEVICE_ATTR_RW(trigger_delay_us);

/* Sysfs: line_status (0=空闲, 1=触发/有效电平) */
static ssize_t line_status_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	int val = trigger_dev_read_logic_cansleep(tdev);

	if (val < 0)
		return val;

	return sysfs_emit(buf, "%d\n", !!val);
}
static DEVICE_ATTR_RO(line_status);

/* Sysfs: line_events (now_ns=<ns> level=<0|1|-1> seq=<next_seq> + ring events) */
static ssize_t line_events_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	struct trigger_dev_line_event *snap;
	unsigned long flags;
	u32 total = 0;
	u64 seq = 0;
	u64 start_seq;
	u64 now_ns;
	int cur_val;
	int len;
	u32 i;

	snap = kmalloc_array(TRIGGER_DEV_EVENT_SHOW_MAX, sizeof(*snap), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	raw_spin_lock_irqsave(&tdev->event_lock, flags);
	seq = tdev->event_seq;
	total = min_t(u32, tdev->event_count, TRIGGER_DEV_EVENT_SHOW_MAX);
	start_seq = seq - total;
	for (i = 0; i < total; i++) {
		u64 idx = (start_seq + i) & (TRIGGER_DEV_EVENT_RING_SIZE - 1U);

		snap[i] = tdev->event_ring[idx];
	}
	raw_spin_unlock_irqrestore(&tdev->event_lock, flags);

	cur_val = trigger_dev_read_logic_cansleep(tdev);
	cur_val = cur_val < 0 ? -1 : !!cur_val;
	now_ns = ktime_get_ns();

	len = sysfs_emit(buf, "now_ns=%llu level=%d seq=%llu\n",
			 now_ns, cur_val, seq);
	for (i = 0; i < total; i++) {
		if (len >= PAGE_SIZE - 64)
			break;
		len += sysfs_emit_at(buf, len, "%llu %llu %u\n",
				   snap[i].seq, snap[i].ts_ns, snap[i].level);
	}

	kfree(snap);
	return len;
}
static DEVICE_ATTR_RO(line_events);

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct trigger_dev *tdev = dev_get_drvdata(dev);
	u64 now = ktime_get_ns();
	u64 ago_us = tdev->last_irq_ns ? div_u64(now - tdev->last_irq_ns, 1000) : 0;

	return sysfs_emit(buf,
			  "enabled=%d irq=%lld ok=%lld fail=%lld suppressed=%lld pending=%d max_pending=%u last_irq_ago_us=%llu input_mode=%s debounce_ms=%u gate_irq=%lld gate_pending_dropped=%lld debounce_us=%u glitch_dropped=%lld holdoff_us=%u holdoff_dropped=%lld activation=%s line_inverter=%d trigger_delay_us=%u started=%lld\n",
			  READ_ONCE(tdev->enabled),
			  atomic64_read(&tdev->irq_count),
			  atomic64_read(&tdev->trigger_ok_count),
			  atomic64_read(&tdev->trigger_fail_count),
			  atomic64_read(&tdev->trigger_suppressed_count),
			  atomic_read(&tdev->trigger_pending),
			  tdev->max_pending,
			  ago_us,
			  trigger_dev_input_mode_name(READ_ONCE(tdev->input_mode)),
			  READ_ONCE(tdev->debounce_ms),
			  atomic64_read(&tdev->gate_irq_count),
			  atomic64_read(&tdev->gate_pending_dropped),
			  READ_ONCE(tdev->debounce_us),
			  atomic64_read(&tdev->glitch_dropped_count),
			  READ_ONCE(tdev->holdoff_us),
			  atomic64_read(&tdev->holdoff_dropped_count),
			  trigger_dev_activation_name(READ_ONCE(tdev->trigger_activation)),
			  READ_ONCE(tdev->line_inverter) ? 1 : 0,
			  READ_ONCE(tdev->trigger_delay_us),
			  atomic64_read(&tdev->trigger_started_count));
}
static DEVICE_ATTR_RO(stats);

static struct attribute *trigger_dev_attrs[] = {
	&dev_attr_input_mode.attr,
	&dev_attr_debounce_us.attr,
	&dev_attr_holdoff_us.attr,
	&dev_attr_line_inverter.attr,
	&dev_attr_trigger_activation.attr,
	&dev_attr_trigger_delay_us.attr,
	&dev_attr_line_status.attr,
	&dev_attr_line_events.attr,
	&dev_attr_mode.attr,
	&dev_attr_pulse_count.attr,
	&dev_attr_pulse_interval_us.attr,
	&dev_attr_result.attr,
	&dev_attr_result_led_enable.attr,
	&dev_attr_enable.attr,
	&dev_attr_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(trigger_dev);

static int trigger_dev_remove(struct platform_device *pdev)
{
	struct trigger_dev *tdev = platform_get_drvdata(pdev);

	if (tdev) {
		hrtimer_cancel(&tdev->debounce_timer);
		hrtimer_cancel(&tdev->level_timer);
		hrtimer_cancel(&tdev->delay_timer);
		cancel_delayed_work_sync(&tdev->debounce_work);
		cancel_work_sync(&tdev->trigger_work);
		cancel_work_sync(&tdev->line_event_notify_work);
	}

	return 0;
}

static const struct of_device_id trigger_dev_of_match[] = {
	{ .compatible = "embedfire,trigger-dev" },
	{ }
};
MODULE_DEVICE_TABLE(of, trigger_dev_of_match);

static struct platform_driver trigger_dev_driver = {
	.probe  = trigger_dev_probe,
	.remove = trigger_dev_remove,
	.driver = {
		.name           = TRIGGER_DEV_MODNAME,
		.of_match_table = of_match_ptr(trigger_dev_of_match),
		.dev_groups     = trigger_dev_groups,
	},
};
module_platform_driver(trigger_dev_driver);

MODULE_DESCRIPTION("Generic GPIO input trigger device (camera trigger + optional result LEDs)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS(VFS_internal_I_am_really_a_filesystem_and_am_NOT_a_driver);
