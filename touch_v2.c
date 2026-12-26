#define pr_fmt(fmt) KBUILD_MODNAME ": touch-v2: " fmt

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/hrtimer.h>
#include <linux/input.h>
#include <linux/ktime.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/smp.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/version.h>

#include "abi.h"
#include "touch_v2.h"
#include "dfm_log.h"

/*
 * Touch Aim V2: synthetic multi-touch is queued by the kernel aim thread (or
 * by an ioctl client) and spliced into the real touchscreen stream before its
 * next SYN_REPORT.  The read-proxy backend in touch.c remains independent.
 *
 * S-grade backend (wire-compatible with existing V2 callers):
 *  - the MT protocol is capability driven: optional TOOL_TYPE, PRESSURE,
 *    TOUCH_MAJOR and TOUCH_MINOR axes are only emitted when the bound panel
 *    actually advertises them, and every frame carries the full axis set;
 *  - each press gets a fresh tracking id from a randomized sequence instead
 *    of the fixed 666+slot range, and input.c filters our frames by the
 *    explicit in-flight flag rather than by tracking-id magic numbers;
 *  - the requested aim slot is a logical slot.  A free physical slot is picked
 *    at press time, avoiding real contacts and moving away if a real finger
 *    later takes the slot; up events are only ever sent for synthetic
 *    contacts that we actually announced, never for real slots;
 *  - pressure/area follow a ramp during touchdown and a bounded random walk
 *    around the mean of real values learned from this panel;
 *  - event-pool overflow deliberately lifts already-announced synthetic
 *    contacts instead of silently discarding a batch and leaving stuck
 *    fingers behind.
 */
#define TOUCH_V2_MAX_SLOTS  10
#define TOUCH_V2_MAX_EVENTS 2048
/* Tracking ids 666..675 were the legacy fixed ids; never reuse them. */
#define TOUCH_V2_TRACKING_BASE 666
#define TOUCH_V2_TRACKING_SPAN 65534U

struct touch_v2_cached_event {
    unsigned int type;
    unsigned int code;
    int value;
    int slot; /* physical MT slot this event belongs to */
};

struct touch_v2_axis {
    bool present;
    int minimum;
    int maximum;
};

struct touch_v2_stat {
    s64 sum;
    unsigned int count;
};

struct touch_v2_contact {
    int tracking_id;
    int x;
    int y;
    unsigned int age;
    int pressure_bias;
    int major_bias;
    int minor_bias;
};

static DEFINE_SPINLOCK(g_touch_v2_pool_lock);
static struct touch_v2_cached_event
    g_touch_v2_events[TOUCH_V2_MAX_EVENTS];
static unsigned int g_touch_v2_event_count;

/*
 * Paced V2 mailbox.  aim.c runs at its own sampling rate, which is not the
 * touch panel's frame clock.  Instead of injecting one synthetic frame per
 * aim tick (and another whenever a real SYN happens to arrive), keep only the
 * newest requested finger state here and materialise it on a timer paced by
 * the cadence learned from real SYN_REPORT frames.  The timer touches only
 * the cached panel and never reads or writes game memory.
 */
static struct hrtimer g_touch_v2_pace_timer;
static bool g_touch_v2_pace_timer_initialized;
static bool g_touch_v2_pace_armed;
static bool g_touch_v2_pace_down;
static int g_touch_v2_pace_slot;
static int g_touch_v2_pace_x;
static int g_touch_v2_pace_y;
static bool g_touch_v2_frame_seen;
static ktime_t g_touch_v2_frame_last;
static u64 g_touch_v2_frame_period_ns = 8ULL * NSEC_PER_MSEC;

static enum hrtimer_restart touch_v2_pace_fn(struct hrtimer *timer);

/* Logical (caller) slot -> physical MT slot, and the reverse owner. */
static int g_touch_v2_map[TOUCH_V2_MAX_SLOTS];
static int g_touch_v2_owner[TOUCH_V2_MAX_SLOTS];
static struct touch_v2_contact g_touch_v2_contact[TOUCH_V2_MAX_SLOTS];
/* True while the input core holds one of our synthetic contacts in this slot. */
static bool g_touch_v2_panel_down[TOUCH_V2_MAX_SLOTS];

/* Real contacts observed on the bound touchscreen. */
static bool g_touch_v2_real_down[TOUCH_V2_MAX_SLOTS];
static int g_touch_v2_real_tid[TOUCH_V2_MAX_SLOTS];

static DEFINE_MUTEX(g_touch_v2_init_lock);
static atomic_t g_touch_v2_draining = ATOMIC_INIT(0);
/* CPU currently emitting cached events; only that CPU's recursive
 * input_event calls are synthetic.  A real touch arriving on another CPU
 * during kick() must still be observed so we never overwrite its slot. */
static int g_touch_v2_emit_cpu = -1;
static struct kprobe g_touch_v2_input_event_kp;
static struct kprobe g_touch_v2_input_inject_event_kp;
static bool g_touch_v2_input_event_registered;
static bool g_touch_v2_input_inject_event_registered;
static bool g_touch_v2_state_initialized;

/* aim.c's kthread may tick before userspace sends TOUCH_IOC_INIT_V2. */
static bool g_touch_v2_initialized;

/* Bound touchscreen device and its cached capabilities. */
static struct input_dev *g_touch_v2_panel_dev;
static int g_touch_v2_real_slot;
#define TOUCH_V2_RETIRED_MAX 4
static struct input_dev *g_touch_v2_retired[TOUCH_V2_RETIRED_MAX];
static int g_touch_v2_retired_count;
static struct work_struct g_touch_v2_put_work;
static bool g_touch_v2_work_initialized;
static int g_touch_v2_panel_x_min;
static int g_touch_v2_panel_x_max;
static int g_touch_v2_panel_y_min;
static int g_touch_v2_panel_y_max;
static bool g_touch_v2_panel_ready;
static bool g_touch_v2_report_tool_type;
static bool g_touch_v2_btn_supported;
static bool g_touch_v2_real_btn_down;
static bool g_touch_v2_btn_owned;
static struct touch_v2_axis g_touch_v2_ax_pressure;
static struct touch_v2_axis g_touch_v2_ax_major;
static struct touch_v2_axis g_touch_v2_ax_minor;
static struct touch_v2_stat g_touch_v2_stat_pressure;
static struct touch_v2_stat g_touch_v2_stat_major;
static struct touch_v2_stat g_touch_v2_stat_minor;
static u32 g_touch_v2_rng_state;
static int g_touch_v2_next_tid;

static bool touch_v2_is_touchscreen(struct input_dev *dev)
{
    if (!dev)
        return false;

    /* MT axes only: some vendor touch drivers do not report
     * EV_KEY/BTN_TOUCH/BTN_TOOL_FINGER.  ABS_MT_SLOT stays mandatory because
     * injection isolates itself in a virtual slot. */
    return test_bit(EV_ABS, dev->evbit) &&
           test_bit(ABS_MT_SLOT, dev->absbit) &&
           test_bit(ABS_MT_TRACKING_ID, dev->absbit) &&
           test_bit(ABS_MT_POSITION_X, dev->absbit) &&
           test_bit(ABS_MT_POSITION_Y, dev->absbit);
}

/* Read-only visibility for the kinput probe (input.c): every event emitted by
 * touch_v2 while this is non-zero is synthetic and must not move the menu. */
bool touch_v2_is_injecting(void)
{
    return atomic_read(&g_touch_v2_draining) != 0 &&
           READ_ONCE(g_touch_v2_emit_cpu) == raw_smp_processor_id();
}

static u32 touch_v2_rng_locked(void)
{
    u32 x = g_touch_v2_rng_state;

    if (!x)
        x = 0x6d2b79f5U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (!x)
        x = 0xa341316cU;
    g_touch_v2_rng_state = x;
    return x;
}

static int touch_v2_rand_range_locked(int low, int high)
{
    u32 span;

    if (high <= low)
        return low;
    span = (u32)(high - low + 1);
    return low + (int)(touch_v2_rng_locked() % span);
}

static void touch_v2_reset_slots_locked(void)
{
    int i;

    g_touch_v2_event_count = 0;
    g_touch_v2_pace_down = false;
    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i) {
        g_touch_v2_map[i] = -1;
        g_touch_v2_owner[i] = -1;
        memset(&g_touch_v2_contact[i], 0, sizeof(g_touch_v2_contact[i]));
        g_touch_v2_panel_down[i] = false;
        g_touch_v2_real_down[i] = false;
        g_touch_v2_real_tid[i] = -1;
    }
    g_touch_v2_real_slot = 0;
    g_touch_v2_real_btn_down = false;
    g_touch_v2_btn_owned = false;
}

static void touch_v2_reset_axis(struct input_dev *dev, unsigned int axis,
                                struct touch_v2_axis *out)
{
    memset(out, 0, sizeof(*out));
    if (!dev->absinfo || !test_bit(axis, dev->absbit))
        return;
    if (dev->absinfo[axis].maximum <= dev->absinfo[axis].minimum)
        return;
    out->present = true;
    out->minimum = dev->absinfo[axis].minimum;
    out->maximum = dev->absinfo[axis].maximum;
}

static void touch_v2_append_locked(unsigned int type, unsigned int code,
                                   int value, int slot)
{
    struct touch_v2_cached_event *event;

    if (g_touch_v2_event_count >= TOUCH_V2_MAX_EVENTS)
        return;

    event = &g_touch_v2_events[g_touch_v2_event_count++];
    event->type = type;
    event->code = code;
    event->value = value;
    event->slot = slot;
}

static bool touch_v2_any_panel_down_locked(void)
{
    int i;

    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i) {
        if (g_touch_v2_panel_down[i])
            return true;
    }
    return false;
}

/* Pool overflow recovery: forget queued transitions, then explicitly lift
 * every synthetic contact that is already live on the input core.  These up
 * events fit easily (at most 2 * MAX_SLOTS) and will be delivered on the next
 * kick/flush, so no synthetic finger can remain stuck. */
static void touch_v2_recover_overflow_locked(void)
{
    int i;

    dfm_warn_ratelimited("event pool full; releasing synthetic contacts\n");
    g_touch_v2_event_count = 0;
    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i) {
        g_touch_v2_map[i] = -1;
        g_touch_v2_owner[i] = -1;
    }
    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i) {
        if (g_touch_v2_panel_down[i]) {
            touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, i, i);
            touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID, -1, i);
        }
        g_touch_v2_panel_down[i] = false;
        memset(&g_touch_v2_contact[i], 0, sizeof(g_touch_v2_contact[i]));
    }
}

static void touch_v2_make_room_locked(unsigned int needed)
{
    if (needed > TOUCH_V2_MAX_EVENTS)
        return;
    if (g_touch_v2_event_count + needed > TOUCH_V2_MAX_EVENTS)
        touch_v2_recover_overflow_locked();
}

static void touch_v2_learn_axis_locked(struct touch_v2_stat *stat,
                                       const struct touch_v2_axis *axis,
                                       int value)
{
    if (!axis->present || value <= axis->minimum || value > axis->maximum)
        return;
    if (stat->count == 0) {
        stat->sum = value;
        stat->count = 1;
    } else if (stat->count < 32) {
        stat->sum += value;
        stat->count++;
    } else {
        /* Smooth exponential average over real touches on this panel. */
        stat->sum += value - stat->sum / (s64)stat->count;
    }
}

static int touch_v2_clamp_int(int value, int low, int high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return value;
}

/* Percentage of the axis range relative to its learned mean, with a bounded
 * per-contact random walk (bias is in per-mille). */
static int touch_v2_axis_value_locked(const struct touch_v2_axis *axis,
                                      const struct touch_v2_stat *stat,
                                      int fallback_pct, int bias, int ramp_pct)
{
    s64 span, base, value;

    if (!axis->present)
        return 0;
    span = (s64)axis->maximum - (s64)axis->minimum;
    if (span <= 0)
        return axis->minimum;
    if (stat->count)
        base = stat->sum / (s64)stat->count;
    else
        base = (s64)axis->minimum + span * fallback_pct / 100;
    value = base * (s64)(1000 + bias) / 1000;
    value = value * (s64)ramp_pct / 100;
    if (value < axis->minimum)
        value = axis->minimum;
    if (value > axis->maximum)
        value = axis->maximum;
    return (int)value;
}

static void touch_v2_walk_bias_locked(int *bias, int step, int limit)
{
    int delta = touch_v2_rand_range_locked(-step, step);

    *bias = touch_v2_clamp_int(*bias + delta, -limit, limit);
}

static void touch_v2_queue_down_locked(int logical, int x, int y)
{
    struct touch_v2_contact *c;
    int phys, tid;
    bool first;

    /* Recovery may run here and clear every queued mapping, so the mapping is
     * inspected only after room has been guaranteed. */
    touch_v2_make_room_locked(8U);
    phys = g_touch_v2_map[logical];
    first = phys < 0;

    if (first) {
        int i;

        phys = -1;
        if (!g_touch_v2_real_down[logical] &&
            g_touch_v2_owner[logical] < 0)
            phys = logical;
        if (phys < 0) {
            for (i = 1; i < TOUCH_V2_MAX_SLOTS; ++i) {
                int candidate = (logical + i) % TOUCH_V2_MAX_SLOTS;

                if (!g_touch_v2_real_down[candidate] &&
                    g_touch_v2_owner[candidate] < 0) {
                    phys = candidate;
                    break;
                }
            }
        }
        if (phys < 0)
            return;

        tid = -1;
        {
            int tries;

            for (tries = 0; tries < (int)TOUCH_V2_TRACKING_SPAN; ++tries) {
                int candidate = g_touch_v2_next_tid;
                bool used = false;
                int j;

                g_touch_v2_next_tid++;
                if (g_touch_v2_next_tid > (int)TOUCH_V2_TRACKING_SPAN)
                    g_touch_v2_next_tid = 1;
                if (candidate >= TOUCH_V2_TRACKING_BASE &&
                    candidate < TOUCH_V2_TRACKING_BASE + TOUCH_V2_MAX_SLOTS)
                    continue;
                for (j = 0; j < TOUCH_V2_MAX_SLOTS; ++j) {
                    if (g_touch_v2_real_down[j] &&
                        g_touch_v2_real_tid[j] == candidate) {
                        used = true;
                        break;
                    }
                    if (g_touch_v2_contact[j].tracking_id == candidate) {
                        used = true;
                        break;
                    }
                }
                if (!used) {
                    tid = candidate;
                    break;
                }
            }
        }
        if (tid < 0)
            return;

        g_touch_v2_map[logical] = phys;
        g_touch_v2_owner[phys] = logical;
        c = &g_touch_v2_contact[phys];
        memset(c, 0, sizeof(*c));
        c->tracking_id = tid;
        c->pressure_bias = touch_v2_rand_range_locked(-60, 60);
        c->major_bias = touch_v2_rand_range_locked(-50, 50);
        c->minor_bias = touch_v2_rand_range_locked(-50, 50);
    } else {
        c = &g_touch_v2_contact[phys];
        if (c->age < 0xffffffffU)
            c->age++;
        touch_v2_walk_bias_locked(&c->pressure_bias, 45, 180);
        touch_v2_walk_bias_locked(&c->major_bias, 35, 150);
        touch_v2_walk_bias_locked(&c->minor_bias, 35, 150);
    }
    c->x = x;
    c->y = y;

    touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, phys, phys);
    if (first) {
        touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID,
                               c->tracking_id, phys);
        if (g_touch_v2_report_tool_type)
            touch_v2_append_locked(EV_ABS, ABS_MT_TOOL_TYPE,
                                   MT_TOOL_FINGER, phys);
    }
    touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_X, x, phys);
    touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_Y, y, phys);

    if (g_touch_v2_ax_pressure.present) {
        int ramp = c->age == 0 ? 72 : (c->age == 1 ? 90 : 100);
        int value = touch_v2_axis_value_locked(&g_touch_v2_ax_pressure,
                                               &g_touch_v2_stat_pressure,
                                               40, c->pressure_bias, ramp);

        touch_v2_append_locked(EV_ABS, ABS_MT_PRESSURE, value, phys);
    }
    if (g_touch_v2_ax_major.present) {
        int ramp = c->age == 0 ? 65 : (c->age == 1 ? 84 : 100);
        int value = touch_v2_axis_value_locked(&g_touch_v2_ax_major,
                                               &g_touch_v2_stat_major,
                                               18, c->major_bias, ramp);

        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MAJOR, value, phys);
    }
    if (g_touch_v2_ax_minor.present) {
        int ramp = c->age == 0 ? 65 : (c->age == 1 ? 84 : 100);
        int value = touch_v2_axis_value_locked(&g_touch_v2_ax_minor,
                                               &g_touch_v2_stat_minor,
                                               14, c->minor_bias, ramp);

        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MINOR, value, phys);
    }
}

static void touch_v2_queue_up_locked(int logical)
{
    int phys;

    touch_v2_make_room_locked(2U);
    phys = g_touch_v2_map[logical];
    if (phys < 0)
        return;
    touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, phys, phys);
    touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID, -1, phys);
    g_touch_v2_map[logical] = -1;
    g_touch_v2_owner[phys] = -1;
    memset(&g_touch_v2_contact[phys], 0, sizeof(g_touch_v2_contact[phys]));
}

static void touch_v2_drop_queued_slot_locked(int slot)
{
    unsigned int i, out = 0;

    for (i = 0; i < g_touch_v2_event_count; ++i) {
        if (g_touch_v2_events[i].slot == slot)
            continue;
        if (out != i)
            g_touch_v2_events[out] = g_touch_v2_events[i];
        out++;
    }
    g_touch_v2_event_count = out;
}

static void touch_v2_note_real_down_locked(int slot, int tid)
{
    int logical = g_touch_v2_owner[slot];

    g_touch_v2_real_down[slot] = true;
    g_touch_v2_real_tid[slot] = tid;

    /* The real driver re-used a slot that still held a synthetic contact.
     * Hand the slot over to the real finger immediately: cancel what we had
     * queued for it and forget the mapping, so the next aim tick picks a
     * different free slot instead of overwriting the user's touch. */
    if (logical >= 0) {
        g_touch_v2_map[logical] = -1;
        g_touch_v2_owner[slot] = -1;
        memset(&g_touch_v2_contact[slot], 0,
               sizeof(g_touch_v2_contact[slot]));
        touch_v2_drop_queued_slot_locked(slot);
        g_touch_v2_panel_down[slot] = false;
    }
}

static void touch_v2_observe_real_locked(struct input_dev *dev,
                                         unsigned int type,
                                         unsigned int code, int *value)
{
    int v = *value;

    if (dev != g_touch_v2_panel_dev || type != EV_ABS)
        return;
    switch (code) {
    case ABS_MT_SLOT:
        g_touch_v2_real_slot = v;
        break;
    case ABS_MT_TRACKING_ID:
        if (g_touch_v2_real_slot < 0 ||
            g_touch_v2_real_slot >= TOUCH_V2_MAX_SLOTS)
            break;
        if (v >= 0) {
            touch_v2_note_real_down_locked(g_touch_v2_real_slot, v);
        } else {
            g_touch_v2_real_down[g_touch_v2_real_slot] = false;
            g_touch_v2_real_tid[g_touch_v2_real_slot] = -1;
        }
        break;
    case ABS_MT_PRESSURE:
        touch_v2_learn_axis_locked(&g_touch_v2_stat_pressure,
                                   &g_touch_v2_ax_pressure, v);
        break;
    case ABS_MT_TOUCH_MAJOR:
        touch_v2_learn_axis_locked(&g_touch_v2_stat_major,
                                   &g_touch_v2_ax_major, v);
        break;
    case ABS_MT_TOUCH_MINOR:
        touch_v2_learn_axis_locked(&g_touch_v2_stat_minor,
                                   &g_touch_v2_ax_minor, v);
        break;
    default:
        break;
    }
}

/* Real BTN_TOUCH=0 must not release the button while a synthetic contact is
 * still on the panel.  The value is changed in the probed call's register;
 * otherwise the driver's own event would undo the held BTN_TOUCH. */
static void touch_v2_observe_btn_locked(struct input_dev *dev,
                                        unsigned int type,
                                        unsigned int code, int *value)
{
    if (dev != g_touch_v2_panel_dev || type != EV_KEY || code != BTN_TOUCH)
        return;
    if (!*value) {
        g_touch_v2_real_btn_down = false;
        if (g_touch_v2_btn_supported && g_touch_v2_btn_owned &&
            touch_v2_any_panel_down_locked()) {
            *value = 1;
            g_touch_v2_btn_owned = true;
        }
    } else {
        g_touch_v2_real_btn_down = true;
    }
}

static void touch_v2_put_workfn(struct work_struct *work)
{
    struct input_dev *retired[TOUCH_V2_RETIRED_MAX];
    unsigned long flags;
    int count;
    int i;

    (void)work;
    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    count = g_touch_v2_retired_count;
    for (i = 0; i < count; ++i)
        retired[i] = g_touch_v2_retired[i];
    g_touch_v2_retired_count = 0;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    for (i = 0; i < count; ++i)
        put_device(&retired[i]->dev);
}

/* Cache the bound touchscreen's capabilities and hold a device reference for
 * touch_v2_kick().  Called from kprobe pre-handlers (atomic): get_device() is
 * atomic-safe, put_device() is deferred to the put work. */
static void touch_v2_cache_panel(struct input_dev *dev)
{
    struct input_dev *old = NULL;
    bool schedule_put = false;
    unsigned long flags;

    if (!dev || !touch_v2_is_touchscreen(dev))
        return;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    /* Never switch/reset slots in the middle of an injected gesture.  Input
     * stacks may create another touchscreen-looking device dynamically; it
     * must not orphan or release contacts on the panel we are driving. */
    if (g_touch_v2_panel_dev && g_touch_v2_panel_dev != dev &&
        (g_touch_v2_event_count || g_touch_v2_pace_down ||
         g_touch_v2_btn_owned || touch_v2_any_panel_down_locked())) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    if (g_touch_v2_panel_dev && g_touch_v2_panel_dev != dev &&
        g_touch_v2_retired_count >= TOUCH_V2_RETIRED_MAX) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    if (g_touch_v2_panel_dev != dev) {
        get_device(&dev->dev);
        old = g_touch_v2_panel_dev;
        g_touch_v2_panel_dev = dev;
        if (old)
            touch_v2_reset_slots_locked();
        if (dev->absinfo) {
            g_touch_v2_panel_x_min = dev->absinfo[ABS_MT_POSITION_X].minimum;
            g_touch_v2_panel_x_max = dev->absinfo[ABS_MT_POSITION_X].maximum;
            g_touch_v2_panel_y_min = dev->absinfo[ABS_MT_POSITION_Y].minimum;
            g_touch_v2_panel_y_max = dev->absinfo[ABS_MT_POSITION_Y].maximum;
            WRITE_ONCE(g_touch_v2_panel_ready, true);
        } else {
            WRITE_ONCE(g_touch_v2_panel_ready, false);
        }
        memset(&g_touch_v2_stat_pressure, 0, sizeof(g_touch_v2_stat_pressure));
        memset(&g_touch_v2_stat_major, 0, sizeof(g_touch_v2_stat_major));
        memset(&g_touch_v2_stat_minor, 0, sizeof(g_touch_v2_stat_minor));
        touch_v2_reset_axis(dev, ABS_MT_PRESSURE, &g_touch_v2_ax_pressure);
        touch_v2_reset_axis(dev, ABS_MT_TOUCH_MAJOR, &g_touch_v2_ax_major);
        touch_v2_reset_axis(dev, ABS_MT_TOUCH_MINOR, &g_touch_v2_ax_minor);
        g_touch_v2_report_tool_type =
            test_bit(ABS_MT_TOOL_TYPE, dev->absbit) && dev->absinfo != NULL;
        g_touch_v2_btn_supported =
            test_bit(EV_KEY, dev->evbit) && test_bit(BTN_TOUCH, dev->keybit);
        g_touch_v2_real_btn_down = false;
        g_touch_v2_btn_owned = false;
        if (old) {
            if (g_touch_v2_retired_count < TOUCH_V2_RETIRED_MAX) {
                g_touch_v2_retired[g_touch_v2_retired_count++] = old;
                schedule_put = true;
            }
        }
    }
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    if (schedule_put && READ_ONCE(g_touch_v2_work_initialized))
        schedule_work(&g_touch_v2_put_work);
}

/* Keep the BTN_TOUCH key consistent with our synthetic contacts on devices
 * that require EV_KEY/BTN_TOUCH alongside MT slots. */
static void touch_v2_sync_btn_locked(struct input_dev *dev)
{
    if (!g_touch_v2_btn_supported)
        return;
    if (touch_v2_any_panel_down_locked()) {
        input_event(dev, EV_KEY, BTN_TOUCH, 1);
        g_touch_v2_btn_owned = true;
    } else if (g_touch_v2_btn_owned && !g_touch_v2_real_btn_down) {
        input_event(dev, EV_KEY, BTN_TOUCH, 0);
        g_touch_v2_btn_owned = false;
    } else if (g_touch_v2_real_btn_down) {
        g_touch_v2_btn_owned = false;
    }
}

/* Caller holds g_touch_v2_pool_lock and has set g_touch_v2_draining. */
static void touch_v2_emit_batch_locked(struct input_dev *dev, bool close_frame)
{
    unsigned int i;

    for (i = 0; i < g_touch_v2_event_count; ++i) {
        const struct touch_v2_cached_event *event = &g_touch_v2_events[i];

        if (event->type == EV_ABS && event->code == ABS_MT_TRACKING_ID &&
            event->slot >= 0 && event->slot < TOUCH_V2_MAX_SLOTS)
            g_touch_v2_panel_down[event->slot] = event->value >= 0;
        input_event(dev, event->type, event->code, event->value);
    }
    g_touch_v2_event_count = 0;

    touch_v2_sync_btn_locked(dev);

    /* Hand the input core's current slot back to the real touch; in the
     * inline path the driver's own SYN_REPORT still to be processed closes the
     * frame.  kick() has no following driver frame, so it closes it itself. */
    input_event(dev, EV_ABS, ABS_MT_SLOT, g_touch_v2_real_slot);
    if (close_frame)
        input_event(dev, EV_SYN, SYN_REPORT, 0);
}

/* Learn the panel's real frame cadence without letting idle gaps pollute the
 * estimate.  Runs in process/softirq context under g_touch_v2_pool_lock for
 * every genuine SYN_REPORT of the bound panel (never our own synthetic one:
 * touch_v2_handle_real() already filters is_injecting()). */
static void touch_v2_note_real_frame_locked(void)
{
    ktime_t now = ktime_get();

    if (g_touch_v2_frame_seen) {
        u64 delta = (u64)ktime_to_ns(ktime_sub(now, g_touch_v2_frame_last));

        if (delta >= NSEC_PER_MSEC / 2 && delta <= 50ULL * NSEC_PER_MSEC) {
            u64 period = g_touch_v2_frame_period_ns;

            period = period - period / 4 + delta / 4;
            if (period < 2ULL * NSEC_PER_MSEC)
                period = 2ULL * NSEC_PER_MSEC;
            if (period > 20ULL * NSEC_PER_MSEC)
                period = 20ULL * NSEC_PER_MSEC;
            g_touch_v2_frame_period_ns = period;
        }
    }
    g_touch_v2_frame_last = now;
    g_touch_v2_frame_seen = true;
}

/* First deadline: align to the next predicted panel boundary when we have a
 * recent real frame, otherwise start one period from now. */
static ktime_t touch_v2_next_pace_expiry_locked(void)
{
    ktime_t now = ktime_get();
    ktime_t period = ns_to_ktime(g_touch_v2_frame_period_ns);
    ktime_t fallback = ktime_add(now, period);

    if (g_touch_v2_frame_seen) {
        ktime_t boundary = ktime_add(g_touch_v2_frame_last, period);

        if (ktime_after(boundary, now) && ktime_before(boundary, fallback))
            return boundary;
    }
    return fallback;
}

static enum hrtimer_restart touch_v2_pace_fn(struct hrtimer *timer)
{
    enum hrtimer_restart ret = HRTIMER_NORESTART;
    unsigned long flags;
    struct input_dev *dev;

    if (!READ_ONCE(g_touch_v2_initialized))
        return HRTIMER_NORESTART;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    dev = g_touch_v2_panel_dev;
    if (!g_touch_v2_pace_down || !dev ||
        !READ_ONCE(g_touch_v2_initialized)) {
        g_touch_v2_pace_armed = false;
        goto out;
    }
    if (atomic_cmpxchg(&g_touch_v2_draining, 0, 1) != 0) {
        /* A real frame flush owns emission right now; keep the mailbox
         * pending and retry on the next panel period. */
        hrtimer_forward_now(timer, ns_to_ktime(g_touch_v2_frame_period_ns));
        ret = HRTIMER_RESTART;
        goto out;
    }

    WRITE_ONCE(g_touch_v2_emit_cpu, raw_smp_processor_id());
    touch_v2_queue_down_locked(g_touch_v2_pace_slot,
                               g_touch_v2_pace_x, g_touch_v2_pace_y);
    touch_v2_emit_batch_locked(dev, true);
    /* Clear our emitter identity while still holding the pool lock.  Only
     * then release emission right: a real SYN on another CPU can win the
     * cmpxchg and publish its own emit_cpu as soon as draining becomes 0,
     * and must never be overwritten by a late store from this emitter. */
    WRITE_ONCE(g_touch_v2_emit_cpu, -1);
    atomic_set(&g_touch_v2_draining, 0);

    if (g_touch_v2_pace_down) {
        hrtimer_forward_now(timer, ns_to_ktime(g_touch_v2_frame_period_ns));
        ret = HRTIMER_RESTART;
    } else {
        g_touch_v2_pace_armed = false;
    }
out:
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    return ret;
}

static void touch_v2_flush_on_sync(struct input_dev *dev)
{
    unsigned long flags;

    if (!touch_v2_is_touchscreen(dev))
        return;

    /* input_event() below re-enters the probed symbol. */
    if (atomic_cmpxchg(&g_touch_v2_draining, 0, 1) != 0)
        return;
    WRITE_ONCE(g_touch_v2_emit_cpu, raw_smp_processor_id());

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    touch_v2_note_real_frame_locked();
    if (g_touch_v2_event_count)
        touch_v2_emit_batch_locked(dev, false);
    /* Release emission right while still under the pool lock.  A concurrent
     * touch_v2_inject(UP) queues its event and calls kick(); if kick observes
     * draining != 0 it assumes the current flush will drain the shared pool.
     * Clearing the flags after unlock left a window where the flush had
     * already drained the pool but kick skipped it, stranding the UP. */
    WRITE_ONCE(g_touch_v2_emit_cpu, -1);
    atomic_set(&g_touch_v2_draining, 0);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
}

/* Shared by both probed entry points.  *value may be rewritten (BTN_TOUCH). */
static void touch_v2_handle_real(struct input_dev *dev, unsigned int type,
                                 unsigned int code, int *value)
{
    unsigned long flags;

    if (!dev || touch_v2_is_injecting())
        return;

    touch_v2_cache_panel(dev);
    if (dev != READ_ONCE(g_touch_v2_panel_dev))
        return;

    if (type == EV_SYN && code == SYN_REPORT) {
        touch_v2_flush_on_sync(dev);
        return;
    }

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (type == EV_ABS)
        touch_v2_observe_real_locked(dev, type, code, value);
    else if (type == EV_KEY && code == BTN_TOUCH)
        touch_v2_observe_btn_locked(dev, type, code, value);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
}

static int touch_v2_input_event_pre(struct kprobe *p, struct pt_regs *regs)
{
    struct input_dev *dev = (struct input_dev *)regs->regs[0];
    unsigned int type = (unsigned int)regs->regs[1];
    unsigned int code = (unsigned int)regs->regs[2];
    int value = (int)regs->regs[3];

    (void)p;
    touch_v2_handle_real(dev, type, code, &value);
    regs->regs[3] = (unsigned long)value;
    return 0;
}

static int touch_v2_input_inject_event_pre(struct kprobe *p,
                                           struct pt_regs *regs)
{
    struct input_handle *handle = (struct input_handle *)regs->regs[0];
    unsigned int type = (unsigned int)regs->regs[1];
    unsigned int code = (unsigned int)regs->regs[2];
    int value = (int)regs->regs[3];

    (void)p;
    if (!handle)
        return 0;
    touch_v2_handle_real(handle->dev, type, code, &value);
    regs->regs[3] = (unsigned long)value;
    return 0;
}

static int touch_v2_register_hooks_locked(void)
{
    int event_ret = 0;
    int inject_ret = 0;

    if (g_touch_v2_input_event_registered ||
        g_touch_v2_input_inject_event_registered)
        return 0;

    memset(&g_touch_v2_input_event_kp, 0,
           sizeof(g_touch_v2_input_event_kp));
    g_touch_v2_input_event_kp.symbol_name = "input_event";
    g_touch_v2_input_event_kp.pre_handler = touch_v2_input_event_pre;
    event_ret = register_kprobe(&g_touch_v2_input_event_kp);
    if (!event_ret)
        g_touch_v2_input_event_registered = true;
    else
        dfm_warn("register input_event kprobe failed: %d\n", event_ret);

    memset(&g_touch_v2_input_inject_event_kp, 0,
           sizeof(g_touch_v2_input_inject_event_kp));
    g_touch_v2_input_inject_event_kp.symbol_name = "input_inject_event";
    g_touch_v2_input_inject_event_kp.pre_handler =
        touch_v2_input_inject_event_pre;
    inject_ret = register_kprobe(&g_touch_v2_input_inject_event_kp);
    if (!inject_ret)
        g_touch_v2_input_inject_event_registered = true;
    else
        dfm_warn("register input_inject_event kprobe failed: %d\n",
                inject_ret);

    if (!g_touch_v2_input_event_registered) {
        if (g_touch_v2_input_inject_event_registered) {
            unregister_kprobe(&g_touch_v2_input_inject_event_kp);
            g_touch_v2_input_inject_event_registered = false;
        }
        return event_ret ? event_ret : -ENOENT;
    }

    dfm_info("event-pool hooks ready input_event=%d input_inject_event=%d\n",
            g_touch_v2_input_event_registered ? 1 : 0,
            g_touch_v2_input_inject_event_registered ? 1 : 0);
    g_touch_v2_initialized = true;
    return 0;
}

long touch_v2_init(void)
{
    unsigned long flags;
    int ret;

    mutex_lock(&g_touch_v2_init_lock);
    if (!g_touch_v2_pace_timer_initialized) {
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 15, 0)
        hrtimer_setup(&g_touch_v2_pace_timer, touch_v2_pace_fn,
                      CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
#else
        hrtimer_init(&g_touch_v2_pace_timer, CLOCK_MONOTONIC,
                     HRTIMER_MODE_ABS);
        g_touch_v2_pace_timer.function = touch_v2_pace_fn;
#endif
        g_touch_v2_pace_armed = false;
        g_touch_v2_pace_down = false;
        g_touch_v2_frame_seen = false;
        g_touch_v2_frame_period_ns = 8ULL * NSEC_PER_MSEC;
        g_touch_v2_pace_timer_initialized = true;
    }
    if (!g_touch_v2_work_initialized) {
        INIT_WORK(&g_touch_v2_put_work, touch_v2_put_workfn);
        g_touch_v2_work_initialized = true;
    }
    if (!g_touch_v2_state_initialized) {
        spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
        touch_v2_reset_slots_locked();
        memset(&g_touch_v2_stat_pressure, 0, sizeof(g_touch_v2_stat_pressure));
        memset(&g_touch_v2_stat_major, 0, sizeof(g_touch_v2_stat_major));
        memset(&g_touch_v2_stat_minor, 0, sizeof(g_touch_v2_stat_minor));
        memset(&g_touch_v2_ax_pressure, 0, sizeof(g_touch_v2_ax_pressure));
        memset(&g_touch_v2_ax_major, 0, sizeof(g_touch_v2_ax_major));
        memset(&g_touch_v2_ax_minor, 0, sizeof(g_touch_v2_ax_minor));
        g_touch_v2_report_tool_type = false;
        g_touch_v2_btn_supported = false;
        g_touch_v2_rng_state = get_random_u32();
        if (!g_touch_v2_rng_state)
            g_touch_v2_rng_state = 0x6d2b79f5U;
        g_touch_v2_next_tid = 1 + (int)(touch_v2_rng_locked() %
                                        (TOUCH_V2_TRACKING_SPAN - 1U));
        g_touch_v2_state_initialized = true;
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    }
    ret = touch_v2_register_hooks_locked();
    mutex_unlock(&g_touch_v2_init_lock);
    return ret;
}

long touch_v2_event(void __user *arg)
{
    struct touch_event_req req;
    unsigned long flags;
    long ret = 0;

    if (!arg)
        return -EINVAL;
    if (copy_from_user(&req, arg, sizeof(req)))
        return -EFAULT;
    if (req.slot < 0 || req.slot >= TOUCH_V2_MAX_SLOTS)
        return -EINVAL;

    ret = touch_v2_init();
    if (ret < 0)
        return ret;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (req.down)
        touch_v2_queue_down_locked(req.slot, req.x, req.y);
    else
        touch_v2_queue_up_locked(req.slot);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    return ret;
}

void touch_v2_release_all(void)
{
    unsigned long flags;
    int i;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    g_touch_v2_pace_down = false;
    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i)
        touch_v2_queue_up_locked(i);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    if (g_touch_v2_pace_timer_initialized)
        hrtimer_cancel(&g_touch_v2_pace_timer);
    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    g_touch_v2_pace_armed = false;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    /* Deliver the ups now: with no real touch frame there is no SYN_REPORT
     * coming, so the synthetic fingers would stay pressed on the panel and
     * touch_v2_has_pending_events() would keep module unload blocked. */
    touch_v2_kick();

    /* No deliverable device / backend not initialised: those ups never
     * reached any panel, drop them so the pending check cannot stay true. */
    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (g_touch_v2_event_count &&
        (!READ_ONCE(g_touch_v2_initialized) || !g_touch_v2_panel_dev)) {
        touch_v2_reset_slots_locked();
    }
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
}

bool touch_v2_has_pending_events(void)
{
    unsigned long flags;
    bool pending;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    pending = g_touch_v2_event_count != 0;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    return pending;
}

/* aim.c injects a virtual touch from process context without going through
 * userspace memory copies.  Uninitialised pool returns -EAGAIN.
 *
 * Down: update the latest desired finger state and arm the paced mailbox;
 * the hrtimer emits one frame per learned panel period with the newest x/y.
 * Up: cancel the mailbox, queue the real tracking-id release immediately and
 * deliver it now (there may be no later real frame to flush it). */
long touch_v2_inject(int slot, int x, int y, int down)
{
    unsigned long flags;

    if (!READ_ONCE(g_touch_v2_initialized) ||
        !READ_ONCE(g_touch_v2_pace_timer_initialized))
        return -EAGAIN;
    if (slot < 0 || slot >= TOUCH_V2_MAX_SLOTS)
        return -EINVAL;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (down) {
        g_touch_v2_pace_down = true;
        g_touch_v2_pace_slot = slot;
        g_touch_v2_pace_x = x;
        g_touch_v2_pace_y = y;
        if (!g_touch_v2_pace_armed && g_touch_v2_panel_dev) {
            g_touch_v2_pace_armed = true;
            hrtimer_start(&g_touch_v2_pace_timer,
                          touch_v2_next_pace_expiry_locked(),
                          HRTIMER_MODE_ABS);
        }
    } else {
        g_touch_v2_pace_down = false;
        touch_v2_queue_up_locked(slot);
        if (g_touch_v2_pace_armed &&
            hrtimer_try_to_cancel(&g_touch_v2_pace_timer) >= 0)
            g_touch_v2_pace_armed = false;
    }
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    if (!down)
        touch_v2_kick();
    return 0;
}

/* Deliver the pool without waiting for a real touch frame.  Mirrors the
 * inline SYN_REPORT flush but targets the cached panel device and closes the
 * frame itself since no real driver frame follows. */
void touch_v2_kick(void)
{
    struct input_dev *dev;
    unsigned long flags;

    if (!READ_ONCE(g_touch_v2_initialized))
        return;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    dev = READ_ONCE(g_touch_v2_panel_dev);
    if (!dev || !g_touch_v2_event_count) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }

    /* Events emitted by input_event() below bypass our own pre-handlers and
     * are tagged synthetic for the kinput probe as well. */
    if (atomic_cmpxchg(&g_touch_v2_draining, 0, 1) != 0) {
        /* A flush on another CPU already owns emission and will drain the
         * same pool under this lock. */
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    WRITE_ONCE(g_touch_v2_emit_cpu, raw_smp_processor_id());
    touch_v2_emit_batch_locked(dev, true);
    /* Identity first, then the draining flag: a real SYN racing for emission
     * right must not have its emit_cpu overwritten by our late store. */
    WRITE_ONCE(g_touch_v2_emit_cpu, -1);
    atomic_set(&g_touch_v2_draining, 0);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
}

/* Raw panel range cached at first touchscreen recognition; false when
 * unknown or uninitialised.  aim.c skips the tick and reports -EAGAIN. */
bool touch_v2_panel_range(int *xmin, int *xmax, int *ymin, int *ymax)
{
    unsigned long flags;
    int ax_min, ax_max, ay_min, ay_max;

    if (!xmin || !xmax || !ymin || !ymax)
        return false;

    /* Coordinate axes and ready are published together by cache_panel()
     * from atomic kprobe context; take the same lock for a coherent snapshot
     * while another input device is being recognized. */
    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (!READ_ONCE(g_touch_v2_initialized) ||
        !READ_ONCE(g_touch_v2_panel_ready)) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return false;
    }
    ax_min = g_touch_v2_panel_x_min;
    ax_max = g_touch_v2_panel_x_max;
    ay_min = g_touch_v2_panel_y_min;
    ay_max = g_touch_v2_panel_y_max;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    if (ax_max <= ax_min || ay_max <= ay_min)
        return false;

    *xmin = ax_min;
    *xmax = ax_max;
    *ymin = ay_min;
    *ymax = ay_max;
    return true;
}

void touch_v2_exit(void)
{
    struct input_dev *panel_dev;
    struct input_dev *retired[TOUCH_V2_RETIRED_MAX];
    int retired_count;
    int i;
    unsigned long flags;

    WRITE_ONCE(g_touch_v2_initialized, false);
    if (g_touch_v2_pace_timer_initialized)
        hrtimer_cancel(&g_touch_v2_pace_timer);

    mutex_lock(&g_touch_v2_init_lock);
    if (g_touch_v2_input_inject_event_registered) {
        unregister_kprobe(&g_touch_v2_input_inject_event_kp);
        g_touch_v2_input_inject_event_registered = false;
    }
    if (g_touch_v2_input_event_registered) {
        unregister_kprobe(&g_touch_v2_input_event_kp);
        g_touch_v2_input_event_registered = false;
    }
    mutex_unlock(&g_touch_v2_init_lock);

    if (g_touch_v2_work_initialized)
        cancel_work_sync(&g_touch_v2_put_work);

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    g_touch_v2_pace_down = false;
    g_touch_v2_pace_armed = false;
    touch_v2_reset_slots_locked();
    memset(&g_touch_v2_stat_pressure, 0, sizeof(g_touch_v2_stat_pressure));
    memset(&g_touch_v2_stat_major, 0, sizeof(g_touch_v2_stat_major));
    memset(&g_touch_v2_stat_minor, 0, sizeof(g_touch_v2_stat_minor));
    g_touch_v2_report_tool_type = false;
    g_touch_v2_btn_supported = false;
    panel_dev = g_touch_v2_panel_dev;
    g_touch_v2_panel_dev = NULL;
    retired_count = g_touch_v2_retired_count;
    for (i = 0; i < retired_count; ++i) {
        retired[i] = g_touch_v2_retired[i];
        g_touch_v2_retired[i] = NULL;
    }
    g_touch_v2_retired_count = 0;
    WRITE_ONCE(g_touch_v2_panel_ready, false);
    g_touch_v2_state_initialized = false;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    atomic_set(&g_touch_v2_draining, 0);
    WRITE_ONCE(g_touch_v2_emit_cpu, -1);

    if (panel_dev)
        put_device(&panel_dev->dev);
    for (i = 0; i < retired_count; ++i)
        put_device(&retired[i]->dev);
}
