#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/sched.h>
#include <linux/cpufreq.h>
#include <linux/ktime.h>
#include <linux/pm_qos.h>
#include <linux/workqueue.h>
#include <linux/bitops.h>

#include "xiaomi_touch.h"

#define DEVICE_NAME_LEN_MAX 64
#define XIAOMI_TOUCH_VENDOR_ID 0x06C2
#define XIAOMI_TOUCH_DMA_LATENCY_US 100
#define XIAOMI_TOUCH_INPUT_BOOST_FREQ_KHZ 1075200
#define XIAOMI_TOUCH_INPUT_BOOST_MS 40
#define XIAOMI_TOUCH_INPUT_BOOST_MIN_INTERVAL_NS (150ULL * NSEC_PER_MSEC)

typedef enum {
	ACTION_DOWN = 0,
	ACTION_MOVE = 1,
	ACTION_UP = 2,
	ACTION_HOVER = 3,
} point_action_t;

typedef enum {
	INPUT_STYLE_FINGER = 0,
	INPUT_STYLE_STYLUS = 1,
	INPUT_STYLE_INVALID,
} input_style_t;

typedef enum {
	FINGER_SLOT = 0,
	FINGER_MAJOR = 1,
	FINGER_MINOR = 2,
	MAX_FINGER_POINT_PROP = 10
} finger_point_prop_t;

typedef enum {
	STYLUS_SLOT = 0,
	STYLUS_TILT_X = 1,
	STYLUS_TILT_Y = 2,
	STYLUS_DISTANCE = 3,
	STYLUS_PRESSURE = 4,
	MAX_STYLUS_POINT_PROP = 10
} stylus_point_prop_t;

typedef struct hal_report_piont {
	input_style_t input_style;
	union {
		struct {
			s32 x;
			s32 y;
			s32 prop[MAX_FINGER_POINT_PROP];
			point_action_t point_action;
		} finger;

		struct {
			s32 x;
			s32 y;
			s32 prop[MAX_STYLUS_POINT_PROP];
			point_action_t point_action;
		} stylus;
	};
} hal_report_piont_t;

static struct input_dev *input_devs[MAX_TOUCH_PANEL_COUNT];
static struct input_dev *stylus_input_devs[MAX_TOUCH_PANEL_COUNT];
static struct mutex ts_report_mutex[MAX_TOUCH_PANEL_COUNT];

static struct pm_qos_request touch_qos_req[MAX_TOUCH_PANEL_COUNT];
static bool touch_qos_added[MAX_TOUCH_PANEL_COUNT];
static bool touch_qos_active[MAX_TOUCH_PANEL_COUNT];
static DEFINE_MUTEX(touch_qos_mutex);
static bool touch_evdev_bypass[MAX_TOUCH_PANEL_COUNT];

static struct freq_qos_request touch_freq_qos_req;
static bool touch_freq_qos_added;
static DEFINE_MUTEX(touch_freq_qos_mutex);
static u64 touch_last_boost_ns;

static void xiaomi_touch_boost_rem_work_fn(struct work_struct *work)
{
	mutex_lock(&touch_freq_qos_mutex);
	if (touch_freq_qos_added)
		freq_qos_update_request(&touch_freq_qos_req,
					FREQ_QOS_MIN_DEFAULT_VALUE);
	mutex_unlock(&touch_freq_qos_mutex);
}
static DECLARE_DELAYED_WORK(touch_boost_rem_work,
			    xiaomi_touch_boost_rem_work_fn);

static void xiaomi_touch_boost_work_fn(struct work_struct *work)
{
	struct cpufreq_policy *policy;

	mutex_lock(&touch_freq_qos_mutex);
	if (!touch_freq_qos_added) {
		policy = cpufreq_cpu_get(0);
		if (policy) {
			if (freq_qos_add_request(
				    &policy->constraints, &touch_freq_qos_req,
				    FREQ_QOS_MIN,
				    FREQ_QOS_MIN_DEFAULT_VALUE) >= 0)
				touch_freq_qos_added = true;
			cpufreq_cpu_put(policy);
		}
	}
	if (touch_freq_qos_added) {
		freq_qos_update_request(&touch_freq_qos_req,
					XIAOMI_TOUCH_INPUT_BOOST_FREQ_KHZ);
		mod_delayed_work(system_highpri_wq, &touch_boost_rem_work,
				 msecs_to_jiffies(XIAOMI_TOUCH_INPUT_BOOST_MS));
	}
	mutex_unlock(&touch_freq_qos_mutex);
}
static DECLARE_WORK(touch_boost_work, xiaomi_touch_boost_work_fn);

void xiaomi_touch_set_finger_qos(s8 touch_id, bool active)
{
	bool schedule_boost = false;

	if (IS_TOUCH_ID_INVALID(touch_id))
		return;

	mutex_lock(&touch_qos_mutex);
	if (active) {
		u64 now_ns = ktime_get_ns();

		if (!touch_qos_added[touch_id]) {
			cpu_latency_qos_add_request(&touch_qos_req[touch_id],
						    XIAOMI_TOUCH_DMA_LATENCY_US);
			touch_qos_added[touch_id] = true;
			touch_qos_active[touch_id] = true;
		} else if (!touch_qos_active[touch_id]) {
			cpu_latency_qos_update_request(&touch_qos_req[touch_id],
						       XIAOMI_TOUCH_DMA_LATENCY_US);
			touch_qos_active[touch_id] = true;
		}
		if (now_ns - touch_last_boost_ns >=
		    XIAOMI_TOUCH_INPUT_BOOST_MIN_INTERVAL_NS) {
			touch_last_boost_ns = now_ns;
			schedule_boost = true;
		}
	} else {
		if (touch_qos_added[touch_id] && touch_qos_active[touch_id]) {
			cpu_latency_qos_update_request(&touch_qos_req[touch_id],
						       PM_QOS_DEFAULT_VALUE);
			touch_qos_active[touch_id] = false;
		}
	}
	mutex_unlock(&touch_qos_mutex);

	if (schedule_boost)
		queue_work(system_highpri_wq, &touch_boost_work);
}

bool xiaomi_touch_get_evdev_bypass(s8 touch_id)
{
	if (IS_TOUCH_ID_INVALID(touch_id))
		return false;

	return READ_ONCE(touch_evdev_bypass[touch_id]);
}

static void *report_point_mmap_base = NULL;
static dma_addr_t report_point_phy_base = 0;

static void report_point_mmap_addr_init(void)
{
	if (report_point_mmap_base != NULL) {
		return;
	}
	report_point_mmap_base = kzalloc_retry(PAGE_SIZE, 3);
	if (!report_point_mmap_base) {
		LOG_ERROR("alloc report point mmap addr failed!");
		return;
	}
	report_point_phy_base = virt_to_phys(report_point_mmap_base);
	LOG_INFO("init report point mmap base %p", report_point_mmap_base);
}

static void report_point_mmap_addr_release(void)
{
	int i = 0;
	for (i = 0; i < MAX_TOUCH_PANEL_COUNT; i++) {
		if (input_devs[i] != NULL) {
			return;
		}
		if (stylus_input_devs[i] != NULL) {
			return;
		}
	}
	kzalloc_free(report_point_mmap_base);
	report_point_phy_base = 0;
	report_point_mmap_base = NULL;
	LOG_INFO("release report point mmap");
}

dma_addr_t get_report_point_info_phy_addr(void)
{
	return report_point_phy_base;
}

struct input_dev *register_xiaomi_input_dev(s8 touch_id, int max_x, int max_y,
					    ic_product_code code)
{
	int ret;
	struct input_dev *input_dev = NULL;
	static char name[MAX_TOUCH_PANEL_COUNT][DEVICE_NAME_LEN_MAX];
	static char phys[MAX_TOUCH_PANEL_COUNT][DEVICE_NAME_LEN_MAX];

	if (IS_TOUCH_ID_INVALID(touch_id)) {
		LOG_ERROR("touch id %d is invalid", touch_id);
		return NULL;
	}

	if (input_devs[touch_id] != NULL) {
		LOG_ERROR("touch id %d has been registered", touch_id);
		return input_devs[touch_id];
	}

	input_dev = input_allocate_device();

	if (!input_dev) {
		LOG_ERROR("Failed to allocate input device %d!", touch_id);
		return NULL;
	}

	snprintf(name[touch_id], DEVICE_NAME_LEN_MAX, "Xiaomi_Touch_Input_%d",
		 touch_id);
	snprintf(phys[touch_id], DEVICE_NAME_LEN_MAX, "Xiaomi_Touch_Device_%d",
		 touch_id);
	LOG_INFO("xiaomi allocat !!!,the device is %s, %s, %d, %d",
		 name[touch_id], phys[touch_id], XIAOMI_TOUCH_VENDOR_ID, code);
	input_dev->name = name[touch_id];
	input_dev->phys = phys[touch_id];
	input_dev->id.vendor = XIAOMI_TOUCH_VENDOR_ID;
	input_dev->id.product = code;

	__set_bit(EV_SYN, input_dev->evbit);
	__set_bit(EV_KEY, input_dev->evbit);
	__set_bit(EV_ABS, input_dev->evbit);

	__set_bit(BTN_TOUCH, input_dev->keybit);
	__set_bit(BTN_TOOL_FINGER, input_dev->keybit);
	__set_bit(KEY_WAKEUP, input_dev->keybit);
	__set_bit(KEY_GOTO, input_dev->keybit);

	__set_bit(INPUT_PROP_DIRECT, input_dev->propbit);
	input_mt_init_slots(input_dev, MAX_TOUCH_ID, INPUT_MT_DIRECT);
	input_set_abs_params(input_dev, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	ret = input_register_device(input_dev);
	if (ret) {
		LOG_INFO("Failed to register input device");
		input_free_device(input_dev);
		return NULL;
	}
	mutex_init(&ts_report_mutex[touch_id]);
	input_devs[touch_id] = input_dev;
	report_point_mmap_addr_init();
	LOG_INFO("touch id %d success register input dev", touch_id);

	return input_devs[touch_id];
}
EXPORT_SYMBOL_GPL(register_xiaomi_input_dev);

void unregister_xiaomi_input_dev(s8 touch_id)
{
	struct input_dev *input_dev;

	if (IS_TOUCH_ID_INVALID(touch_id)) {
		LOG_ERROR("touch id %d is invalid", touch_id);
		return;
	}

	input_dev = input_devs[touch_id];

	if (!input_dev) {
		LOG_ERROR("input device is NULL, return");
		return;
	}

	mutex_lock(&touch_qos_mutex);
	if (touch_qos_added[touch_id]) {
		cpu_latency_qos_remove_request(&touch_qos_req[touch_id]);
		touch_qos_added[touch_id] = false;
		touch_qos_active[touch_id] = false;
	}
	mutex_unlock(&touch_qos_mutex);

	input_unregister_device(input_dev);

	input_devs[touch_id] = NULL;

	{
		bool any_left = false;
		int i;

		for (i = 0; i < MAX_TOUCH_PANEL_COUNT; i++) {
			if (input_devs[i] != NULL) {
				any_left = true;
				break;
			}
		}
		if (!any_left) {
			cancel_work_sync(&touch_boost_work);
			cancel_delayed_work_sync(&touch_boost_rem_work);
			mutex_lock(&touch_freq_qos_mutex);
			if (touch_freq_qos_added) {
				freq_qos_remove_request(&touch_freq_qos_req);
				touch_freq_qos_added = false;
			}
			mutex_unlock(&touch_freq_qos_mutex);
		}
	}

	report_point_mmap_addr_release();
	LOG_INFO("touch id %d success unregister input dev", touch_id);

	return;
}
EXPORT_SYMBOL_GPL(unregister_xiaomi_input_dev);

struct input_dev *register_xiaomi_stylus_input_dev(s8 touch_id, int max_x,
						   int max_y,
						   ic_product_code code)
{
	int ret;
	struct input_dev *stylus_input_dev = NULL;
	static char name[MAX_TOUCH_PANEL_COUNT][DEVICE_NAME_LEN_MAX];
	static char phys[MAX_TOUCH_PANEL_COUNT][DEVICE_NAME_LEN_MAX];

	if (IS_TOUCH_ID_INVALID(touch_id)) {
		LOG_ERROR("touch id %d is invalid", touch_id);
		return NULL;
	}

	if (stylus_input_devs[touch_id] != NULL) {
		return stylus_input_devs[touch_id];
	}

	stylus_input_dev = input_allocate_device();

	if (!stylus_input_dev) {
		LOG_INFO("Failed to allocate input device %d!", touch_id);
		return NULL;
	}

	snprintf(name[touch_id], DEVICE_NAME_LEN_MAX,
		 "Xiaomi_Touch_Stylus_Input_%d", touch_id);
	snprintf(phys[touch_id], DEVICE_NAME_LEN_MAX,
		 "Xiaomi_Touch_Stylus_Device_%d", touch_id);
	LOG_INFO("xiaomi allocat !!! the device is %s, %s", name[touch_id],
		 phys[touch_id]);
	stylus_input_dev->name = name[touch_id];
	stylus_input_dev->phys = phys[touch_id];

	__set_bit(EV_SYN, stylus_input_dev->evbit);
	__set_bit(EV_KEY, stylus_input_dev->evbit);
	__set_bit(EV_ABS, stylus_input_dev->evbit);

	__set_bit(BTN_TOUCH, stylus_input_dev->keybit);
	__set_bit(BTN_TOOL_PEN, stylus_input_dev->keybit);
	__set_bit(KEY_WAKEUP, stylus_input_dev->keybit);

	__set_bit(INPUT_PROP_DIRECT, stylus_input_dev->propbit);
	input_set_abs_params(stylus_input_dev, ABS_X, 0, max_x, 0, 0);
	input_set_abs_params(stylus_input_dev, ABS_Y, 0, max_y, 0, 0);
	input_set_abs_params(stylus_input_dev, ABS_PRESSURE, 0, 8191, 0, 0);
	input_set_abs_params(stylus_input_dev, ABS_DISTANCE, 0, 1, 0, 0);
	input_set_abs_params(stylus_input_dev, ABS_TILT_X, -60, 60, 0, 0);
	input_set_abs_params(stylus_input_dev, ABS_TILT_Y, -60, 60, 0, 0);
	ret = input_register_device(stylus_input_dev);
	if (ret) {
		LOG_INFO("Failed to register input device");
		input_free_device(stylus_input_dev);
		return NULL;
	}

	stylus_input_devs[touch_id] = stylus_input_dev;
	report_point_mmap_addr_init();
	LOG_INFO("touch id %d success register input dev", touch_id);

	return stylus_input_devs[touch_id];
}
EXPORT_SYMBOL_GPL(register_xiaomi_stylus_input_dev);

void unregister_xiaomi_stylus_input_dev(s8 touch_id)
{
	struct input_dev *input_dev = stylus_input_devs[touch_id];

	if (!input_dev) {
		LOG_ERROR("input device is NULL, return");
		return;
	}

	input_unregister_device(input_dev);

	stylus_input_devs[touch_id] = NULL;

	report_point_mmap_addr_release();
	LOG_INFO("touch id %d success unregister stylus input dev", touch_id);

	return;
}
EXPORT_SYMBOL_GPL(unregister_xiaomi_stylus_input_dev);

/*
 * Which slots currently hold a contact that reached the input core.  This has
 * to be an unsigned long: __set_bit()/__clear_bit() read-modify-write a full
 * word, so pointing them at a u16 clobbers the six bytes that follow it.
 */
static unsigned long finger_report_point_bitmap[MAX_TOUCH_PANEL_COUNT];

void xiaomi_touch_set_evdev_bypass(s8 touch_id, bool bypass)
{
	struct input_dev *input_dev;
	unsigned long *slots;
	int slot;

	if (IS_TOUCH_ID_INVALID(touch_id))
		return;

	input_dev = input_devs[touch_id];
	if (!input_dev) {
		WRITE_ONCE(touch_evdev_bypass[touch_id], bypass);
		return;
	}

	mutex_lock(&ts_report_mutex[touch_id]);
	if (!touch_evdev_bypass[touch_id] && bypass) {
		slots = &finger_report_point_bitmap[touch_id];
		if (*slots != 0) {
			for_each_set_bit(slot, slots, MAX_TOUCH_ID) {
				input_mt_slot(input_dev, slot);
				input_mt_report_slot_state(input_dev,
							   MT_TOOL_FINGER, 0);
			}
			input_report_key(input_dev, BTN_TOUCH, 0);
			input_report_key(input_dev, BTN_TOOL_FINGER, 0);
			input_sync(input_dev);
		}
	}
	WRITE_ONCE(touch_evdev_bypass[touch_id], bypass);
	mutex_unlock(&ts_report_mutex[touch_id]);
}

static bool report_finger_event(s8 touch_id, struct input_dev *input_dev,
				hal_report_piont_t *report_point,
				bool evdev_bypass)
{
	unsigned long *slots = &finger_report_point_bitmap[touch_id];
	int slot = report_point->finger.prop[FINGER_SLOT];

	/* The slot index comes from userspace and indexes the MT slot array. */
	if (slot < 0 || slot >= MAX_TOUCH_ID) {
		LOG_ERROR("touch id %d slot %d out of range, drop point",
			  touch_id, slot);
		return false;
	}

	if (evdev_bypass) {
		if (report_point->finger.point_action != ACTION_UP)
			__set_bit(slot, slots);
		else
			__clear_bit(slot, slots);
		return false;
	}

	/*
	 * TouchReport owns raw-frame decoding under THP.  Filter its final point
	 * stream here so edge/grip protection changes the actual Android input
	 * event stream rather than only a vendor-HAL bookkeeping value.
	 */
	if (xiaomi_touch_filter_should_suppress(
		    touch_id, slot,
		    report_point->finger.point_action == ACTION_UP,
		    report_point->finger.x, report_point->finger.y,
		    input_abs_get_max(input_dev, ABS_MT_POSITION_X),
		    input_abs_get_max(input_dev, ABS_MT_POSITION_Y)))
		return false;

	if (report_point->finger.point_action != ACTION_UP) {
		input_report_key(input_dev, BTN_TOUCH, 1);
		input_report_key(input_dev, BTN_TOOL_FINGER, 1);
		input_mt_slot(input_dev, slot);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 1);
		input_report_abs(input_dev, ABS_MT_POSITION_X,
				 report_point->finger.x);
		input_report_abs(input_dev, ABS_MT_POSITION_Y,
				 report_point->finger.y);
		input_report_abs(input_dev, ABS_MT_TOUCH_MAJOR,
				 report_point->finger.prop[FINGER_MAJOR]);
		input_report_abs(input_dev, ABS_MT_TOUCH_MINOR,
				 report_point->finger.prop[FINGER_MINOR]);
		__set_bit(slot, slots);
	} else {
		input_mt_slot(input_dev, slot);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 0);
		__clear_bit(slot, slots);
	}
	if (*slots == 0) {
		input_report_key(input_dev, BTN_TOUCH, 0);
		input_report_key(input_dev, BTN_TOOL_FINGER, 0);
	}
	return true;
}

static bool report_stylus_event(s8 touch_id, struct input_dev *stylus_input_dev,
				hal_report_piont_t *report_point)
{
	if (report_point->stylus.point_action != ACTION_UP) {
		input_report_key(stylus_input_dev, BTN_TOUCH, 1);
		input_report_key(stylus_input_dev, BTN_TOOL_PEN, 1);
		input_report_abs(stylus_input_dev, ABS_X,
				 report_point->stylus.x);
		input_report_abs(stylus_input_dev, ABS_Y,
				 report_point->stylus.y);
		input_report_abs(stylus_input_dev, ABS_PRESSURE,
				 report_point->stylus.prop[STYLUS_PRESSURE]);
		input_report_abs(stylus_input_dev, ABS_DISTANCE,
				 report_point->stylus.prop[STYLUS_DISTANCE]);
		input_report_abs(stylus_input_dev, ABS_TILT_X,
				 report_point->stylus.prop[STYLUS_TILT_X]);
		input_report_abs(stylus_input_dev, ABS_TILT_Y,
				 report_point->stylus.prop[STYLUS_TILT_Y]);
	} else {
		input_report_abs(stylus_input_dev, ABS_X, 0);
		input_report_abs(stylus_input_dev, ABS_Y, 0);
		input_report_abs(stylus_input_dev, ABS_PRESSURE, 0);
		input_report_abs(stylus_input_dev, ABS_DISTANCE, 0);
		input_report_abs(stylus_input_dev, ABS_TILT_X, 0);
		input_report_abs(stylus_input_dev, ABS_TILT_Y, 0);
		input_report_key(stylus_input_dev, BTN_TOUCH, 0);
		input_report_key(stylus_input_dev, BTN_TOOL_PEN, 0);
	}
	return true;
}

/* The shared point buffer is a single page, whatever event_count claims. */
#define MAX_REPORT_POINT_COUNT (PAGE_SIZE / sizeof(hal_report_piont_t))

int report_touch_event(s8 touch_id, u8 event_count)
{
	struct input_dev *input_dev = NULL;
	struct input_dev *stylus_input_dev = NULL;
	hal_report_piont_t *event =
		(hal_report_piont_t *)report_point_mmap_base;
	bool finger_reported = false;
	bool stylus_reported = false;
	bool had_finger;
	bool has_finger;
	bool evdev_bypass;
	int index = 0;

	if (IS_TOUCH_ID_INVALID(touch_id)) {
		LOG_ERROR("touch id %d is invalid", touch_id);
		return -1;
	}
	if (event == NULL) {
		LOG_ERROR("event memory is NULL");
		return -1;
	}
	/* event_count is the raw ioctl argument, so bound it before indexing. */
	if (event_count > MAX_REPORT_POINT_COUNT) {
		LOG_ERROR("event count %u exceeds %zu point slots, clamp it",
			  event_count, (size_t)MAX_REPORT_POINT_COUNT);
		event_count = MAX_REPORT_POINT_COUNT;
	}

	input_dev = input_devs[touch_id];
	stylus_input_dev = stylus_input_devs[touch_id];

	mutex_lock(&ts_report_mutex[touch_id]);
	had_finger = finger_report_point_bitmap[touch_id] != 0;
	evdev_bypass = READ_ONCE(touch_evdev_bypass[touch_id]);

	/*
	 * No cond_resched() in this loop: it is bounded by the page above, and
	 * yielding between the input_report_*() calls and the input_sync()
	 * below leaves a half-built frame visible to nobody while the batch
	 * sits unsynced.
	 */
	for (index = 0; index < event_count; index++) {
		if (event[index].input_style == INPUT_STYLE_FINGER) {
			if (input_dev == NULL) {
				LOG_INFO("touch id %d input device is empty ,fail to report!",
					 touch_id);
				continue;
			}
			finger_reported |= report_finger_event(
				touch_id, input_dev, &event[index],
				evdev_bypass);
		} else if (event[index].input_style == INPUT_STYLE_STYLUS) {
			if (stylus_input_dev == NULL) {
				LOG_INFO("touch id %d stylus input device is empty ,fail to report!",
					 touch_id);
				continue;
			}
			stylus_reported |= report_stylus_event(
				touch_id, stylus_input_dev, &event[index]);
		} else {
			LOG_ERROR("input style %d is invalid",
				  event[index].input_style);
		}
	}
	/*
	 * Sync whenever anything reached the input core.  Deriving this from
	 * the last loop iteration instead would strand a whole batch in the
	 * input core's buffer any time its final point was filtered out.
	 */
	if (finger_reported && !evdev_bypass)
		input_sync(input_dev);
	if (stylus_reported)
		input_sync(stylus_input_dev);
	has_finger = finger_report_point_bitmap[touch_id] != 0;
	if (has_finger != had_finger)
		xiaomi_touch_set_finger_qos(touch_id, has_finger);
	mutex_unlock(&ts_report_mutex[touch_id]);
	return 0;
}
