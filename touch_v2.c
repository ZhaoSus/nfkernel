#define pr_fmt(fmt) fmt
#include "dfm_log.h"

#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "abi.h"
#include "touch_v2.h"

/*
 * Touch Aim V2 follows the event-pool design from the supplied kernel
 * touch.h: user requests are cached, then spliced into the real touchscreen
 * stream immediately before its next SYN_REPORT.  The existing read-proxy
 * backend in touch.c remains independent and unchanged.
 */
#define TOUCH_V2_MAX_SLOTS  10
#define TOUCH_V2_MAX_EVENTS 1024
#define TOUCH_V2_TRACKING_BASE 666
/* Largest batch still spliced into the real frame from the kprobe handler;
 * bigger batches fall back to the workqueue instead of extending the
 * IRQ-disabled window. */
#define TOUCH_V2_INLINE_MAX 32

struct touch_v2_cached_event {
    unsigned int type;
    unsigned int code;
    int value;
};

static DEFINE_SPINLOCK(g_touch_v2_pool_lock);
static struct touch_v2_cached_event
    g_touch_v2_events[TOUCH_V2_MAX_EVENTS];
static unsigned int g_touch_v2_event_count;
/* workfn 每帧把事件池拷到这块预分配缓冲再在进程上下文注入：避免每次 flush 都
 * kmalloc 12KB，内存压力下分配失败会丢掉整批事件、让设备侧手指卡住。 */
static struct touch_v2_cached_event *g_touch_v2_batch;
static bool g_touch_v2_slot_active[TOUCH_V2_MAX_SLOTS];
/* Index of the pending ABS_MT_POSITION_X event for a slot in the current
 * batch (or -1). Lets a second update for the same slot within one frame
 * refresh the coordinates in place instead of appending another triplet. */
static int g_touch_v2_pos_idx[TOUCH_V2_MAX_SLOTS];

/* Deferred delivery: the kprobe handler only marks a batch and queues work;
 * input_event() itself always runs in the workqueue's process context, so no
 * input/evdev lock is ever taken from an IRQ-disabled kprobe handler. */
static struct work_struct g_touch_v2_flush_work;
static bool g_touch_v2_work_initialized;
static struct input_dev *g_touch_v2_deliver_dev;
static bool g_touch_v2_work_queued;
static bool g_touch_v2_injecting;
/* 真实触摸当前使用的 ABS_MT_SLOT。注入帧会先选虚拟槽（ABS_MT_SLOT=aim 槽）
 * 才发 POSITION/TRACKING_ID；结束时如果不把消费者（evdev 客户端与 input.c）
 * 的当前槽还回去，之后真实单指帧里驱动对重复槽不发 SLOT 事件，真实手指就
 * 会被落到虚拟槽上：菜单手指被拖到自瞄坐标、抬起清错槽、幽灵按下。
 * 只记录非注入事件（injecting=0）里的 SLOT。 */
static int g_touch_v2_real_slot;
static unsigned long g_touch_v2_injected_batches;
static unsigned long g_touch_v2_injected_events;

/* aim.c 的内核线程可能在用户态发 TOUCH_IOC_INIT_V2 之前就 tick：事件池、
 * flush work、spinlock 都只有 touch_v2_init() 成功后才是有效的，未初始化时
 * 注入/踢送接口必须直接返回 -EAGAIN，绝不能去 spin_lock 或 schedule 一个
 * 还没 INIT_WORK 的 work。touch_v2_exit() 清位。 */
static bool g_touch_v2_initialized;

/* 首次从 input_event 识别到触屏时缓存注入目标与 ABS_MT_POSITION_X/Y 量程：
 * 没有真实触摸在途时 touch_v2_kick() 需要一个投递设备；aim.c 在用户态没给
 * 量程时也要用这里的 raw 量程做逆映射。panel_dev 持有一份 device 引用。 */
static struct input_dev *g_touch_v2_panel_dev;
/* 休眠唤醒/触屏驱动重注册会注销旧 input_dev 再建新的。panel_dev 只缓存一次
 * 的话，没有真实触摸时 touch_v2_kick() 会一直往已注销的旧设备注入，自瞄
 * 静默失效（摸一下屏幕才恢复）。识别到新的触屏设备时替换引用；旧引用不能
 * 在 kprobe 上下文 put_device（可能睡眠），交给独立 work 在进程上下文释放。 */
#define TOUCH_V2_RETIRED_MAX 4
static struct input_dev *g_touch_v2_retired[TOUCH_V2_RETIRED_MAX];
static int g_touch_v2_retired_count;
static struct work_struct g_touch_v2_put_work;
static int g_touch_v2_panel_x_min;
static int g_touch_v2_panel_x_max;
static int g_touch_v2_panel_y_min;
static int g_touch_v2_panel_y_max;
static bool g_touch_v2_panel_ready;

static DEFINE_MUTEX(g_touch_v2_init_lock);
static struct kprobe g_touch_v2_input_event_kp;
static struct kprobe g_touch_v2_input_inject_event_kp;
static bool g_touch_v2_input_event_registered;
static bool g_touch_v2_input_inject_event_registered;

static bool touch_v2_is_touchscreen(struct input_dev *dev)
{
    if (!dev)
        return false;

    /* 与 nfkernel/input.c 的判据保持一致（内核审查 P1）：部分高版本 GKI 的
     * vendor 触屏驱动/外接触屏不上报 EV_KEY+BTN_TOUCH/BTN_TOOL_FINGER，但完全
     * 支持 MT 协议。旧判据会让 touch_v2 永远认不出这类触屏 → panel_ready 永假
     * → 内核自瞄每 tick 只得到 -EAGAIN、永不注入，且没有任何错误上报。
     * ABS_MT_SLOT 必须保留：注入靠槽位与真实手指隔离。 */
    return test_bit(EV_ABS, dev->evbit) &&
           test_bit(ABS_MT_SLOT, dev->absbit) &&
           test_bit(ABS_MT_TRACKING_ID, dev->absbit) &&
           test_bit(ABS_MT_POSITION_X, dev->absbit) &&
           test_bit(ABS_MT_POSITION_Y, dev->absbit);
}

static void touch_v2_reset_pos_idx_locked(void)
{
    int i;

    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i)
        g_touch_v2_pos_idx[i] = -1;
}

static bool touch_v2_make_room_locked(unsigned int needed)
{
    if (needed > TOUCH_V2_MAX_EVENTS)
        return false;

    if (g_touch_v2_event_count + needed > TOUCH_V2_MAX_EVENTS) {
        /* Match the reference event-pool recovery: discard a stale full
         * batch and keep accepting the newest aim state. Reset the announced
         * slots too, so the next down is a complete tracking-id frame rather
         * than an orphaned position-only move. */
        g_touch_v2_event_count = 0;
        memset(g_touch_v2_slot_active, 0,
               sizeof(g_touch_v2_slot_active));
        touch_v2_reset_pos_idx_locked();
        dfm_warn_ratelimited("event pool full; stale batch discarded\n");
        return true;
    }

    return false;
}

static void touch_v2_append_locked(unsigned int type,
                                   unsigned int code, int value)
{
    struct touch_v2_cached_event *event;

    if (g_touch_v2_event_count >= TOUCH_V2_MAX_EVENTS)
        return;

    event = &g_touch_v2_events[g_touch_v2_event_count++];
    event->type = type;
    event->code = code;
    event->value = value;
}

static void touch_v2_queue_down_locked(int slot, int x, int y)
{
    bool first_down = !g_touch_v2_slot_active[slot];
    int idx;

    if (first_down) {
        (void)touch_v2_make_room_locked(8U);
        touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, slot);
        touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID,
                               TOUCH_V2_TRACKING_BASE + slot);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOOL_TYPE,
                               MT_TOOL_FINGER);
        g_touch_v2_pos_idx[slot] = (int)g_touch_v2_event_count;
        touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_X, x);
        touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_Y, y);
        touch_v2_append_locked(EV_ABS, ABS_MT_PRESSURE, 30);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MAJOR, 30);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MINOR, 30);
        g_touch_v2_slot_active[slot] = true;
        return;
    }

    /* Coalesce: a slot that already has a pending triplet in this frame only
     * needs its position refreshed, so a 120 Hz stream stays at one SLOT plus
     * an X/Y pair per frame instead of growing the batch. */
    idx = g_touch_v2_pos_idx[slot];
    if (idx >= 0 && idx + 1 < (int)g_touch_v2_event_count &&
        g_touch_v2_events[idx].type == EV_ABS &&
        g_touch_v2_events[idx].code == ABS_MT_POSITION_X &&
        g_touch_v2_events[idx + 1].code == ABS_MT_POSITION_Y) {
        g_touch_v2_events[idx].value = x;
        g_touch_v2_events[idx + 1].value = y;
        return;
    }

    if (touch_v2_make_room_locked(3U))
        first_down = true;
    if (first_down) {
        touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, slot);
        touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID,
                               TOUCH_V2_TRACKING_BASE + slot);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOOL_TYPE,
                               MT_TOOL_FINGER);
        g_touch_v2_pos_idx[slot] = (int)g_touch_v2_event_count;
        touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_X, x);
        touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_Y, y);
        touch_v2_append_locked(EV_ABS, ABS_MT_PRESSURE, 30);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MAJOR, 30);
        touch_v2_append_locked(EV_ABS, ABS_MT_TOUCH_MINOR, 30);
        g_touch_v2_slot_active[slot] = true;
        return;
    }

    touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, slot);
    g_touch_v2_pos_idx[slot] = (int)g_touch_v2_event_count;
    touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_X, x);
    touch_v2_append_locked(EV_ABS, ABS_MT_POSITION_Y, y);
}

static void touch_v2_queue_up_locked(int slot)
{
    /* 池满/分配失败时 make_room 会丢弃整批并清 slot_active；如果这里因为
     * slot_active=false 提前返回，含 down 的那一批被丢弃后，后续 up 永远
     * 发不出去 → 虚拟手指永久按在游戏里（角色持续移动/开火、视角乱转）。
     * 抬手包是幂等的：对没有按下的槽发 SLOT + TRACKING_ID=-1 没有副作用，
     * 所以始终排队。 */
    (void)touch_v2_make_room_locked(2U);
    touch_v2_append_locked(EV_ABS, ABS_MT_SLOT, slot);
    touch_v2_append_locked(EV_ABS, ABS_MT_TRACKING_ID, -1);
    g_touch_v2_pos_idx[slot] = -1;
    g_touch_v2_slot_active[slot] = false;
}

static void touch_v2_flush_workfn(struct work_struct *work)
{
    struct touch_v2_cached_event *batch;
    struct input_dev *dev;
    struct input_dev *release_dev = NULL;
    unsigned int n;
    unsigned int i;
    unsigned long flags;

    batch = g_touch_v2_batch;

    for (;;) {
        spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
        n = g_touch_v2_event_count;
        dev = g_touch_v2_deliver_dev;
        if (!n || !dev) {
            /* Clear the queued flag under the same lock that producers use.
             * Otherwise a producer that adds events after this check but
             * before the final cleanup would see work_queued=true, skip
             * scheduling, and leave the batch stranded until the next real
             * touch frame. */
            if (dev) {
                g_touch_v2_deliver_dev = NULL;
                release_dev = dev;
            }
            g_touch_v2_work_queued = false;
            spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
            break;
        }
        if (!batch) {
            /* Allocation failed: drop the batch instead of injecting a
             * partial frame. */
            g_touch_v2_event_count = 0;
            g_touch_v2_deliver_dev = NULL;
            g_touch_v2_work_queued = false;
            memset(g_touch_v2_slot_active, 0,
                   sizeof(g_touch_v2_slot_active));
            touch_v2_reset_pos_idx_locked();
            release_dev = dev;
            spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
            break;
        }
        memcpy(batch, g_touch_v2_events, n * sizeof(*batch));
        g_touch_v2_event_count = 0;
        touch_v2_reset_pos_idx_locked();
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

        /* Process context: input_event() takes input/evdev locks and may
         * wake waiters, which is illegal in the kprobe handler. */
        g_touch_v2_injecting = true;
        for (i = 0; i < n; ++i)
            input_event(dev, batch[i].type, batch[i].code,
                        batch[i].value);
        /* 把消费者当前槽位还给真实触摸：否则下一帧真实单指事件（驱动对
         * 重复槽不发 SLOT）会落到虚拟槽上。 */
        input_event(dev, EV_ABS, ABS_MT_SLOT,
                    READ_ONCE(g_touch_v2_real_slot));
        /* Close our own frame so the batch is a complete packet rather than
         * leaking into the next real touch frame. */
        input_event(dev, EV_SYN, SYN_REPORT, 0);
        g_touch_v2_injecting = false;

        g_touch_v2_injected_batches++;
        g_touch_v2_injected_events += n;
        dfm_info_ratelimited("injected %u events (batch %lu, dev=%s, ctx=%s/%d)\n",
                            n, g_touch_v2_injected_batches, dev->name,
                    current->comm, current->pid);
    }

    if (release_dev)
        put_device(&release_dev->dev);
}

/* Fast path: splice the pool into the real frame while the panel''s
 * SYN_REPORT is still being processed. This keeps aiming frame-accurate:
 * the events are emitted before the real SYN reaches the input core, so they
 * belong to the same input frame (no extra frame, no scheduling delay).
 * Only the pool lock is taken, and only to copy the batch out; input_event()
 * itself runs without it. */
static bool touch_v2_flush_inline(struct input_dev *dev)
{
    struct touch_v2_cached_event batch[TOUCH_V2_INLINE_MAX];
    unsigned int n;
    unsigned int i;
    unsigned long flags;

    /* The kprobe is on the global input_event(), so it fires for every input
     * device. Never drain the touch pool into a non-touch device: a key or
     * power-button SYN_REPORT would otherwise steal the queued frame. */
    if (!touch_v2_is_touchscreen(dev))
        return false;

    if (READ_ONCE(g_touch_v2_injecting))
        return true;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    n = g_touch_v2_event_count;
    if (n == 0 || n > TOUCH_V2_INLINE_MAX) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return false;
    }
    memcpy(batch, g_touch_v2_events, n * sizeof(*batch));
    g_touch_v2_event_count = 0;
    touch_v2_reset_pos_idx_locked();
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    g_touch_v2_injecting = true;
    for (i = 0; i < n; ++i)
        input_event(dev, batch[i].type, batch[i].code, batch[i].value);
    /* 归还真实槽位（注入帧第一件事就是 ABS_MT_SLOT=虚拟槽）。仍在
     * g_touch_v2_injecting 内，所以这次 SLOT 不会被当成新的真实槽；
     * input.c 的 kprobe 会正常看到它并把工作副本的当前槽复位。 */
    input_event(dev, EV_ABS, ABS_MT_SLOT, g_touch_v2_real_slot);
    g_touch_v2_injecting = false;

    g_touch_v2_injected_batches++;
    g_touch_v2_injected_events += n;
    /* No logging here: this runs from the input_event kprobe pre_handler in the
     * touch driver's IRQ context; the counters are enough for diagnosis. */
    return true;
}

static void touch_v2_schedule_flush(struct input_dev *dev)
{
    unsigned long flags;

    if (!dev || !touch_v2_is_touchscreen(dev))
        return;
    /* Our own injected frames must not re-enter the queueing path. */
    if (READ_ONCE(g_touch_v2_injecting))
        return;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (!g_touch_v2_event_count || g_touch_v2_work_queued) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    /* Keep the input device alive until the workqueue is done with it. */
    get_device(&dev->dev);
    g_touch_v2_deliver_dev = dev;
    g_touch_v2_work_queued = true;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    schedule_work(&g_touch_v2_flush_work);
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

static void touch_v2_cache_panel(struct input_dev *dev)
{
    struct input_dev *old = NULL;
    bool schedule_put = false;
    unsigned long flags;

    if (!dev)
        return;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    /* 退役数组满时保持原绑定设备：多台触屏交替出帧时，旧实现每个事件都
     * get_device 换绑并丢弃引用（持续泄漏），也会让注入设备/量程每帧跳变。 */
    if (g_touch_v2_panel_dev && g_touch_v2_panel_dev != dev &&
        g_touch_v2_retired_count >= TOUCH_V2_RETIRED_MAX) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    if (g_touch_v2_panel_dev != dev) {
        get_device(&dev->dev);
        old = g_touch_v2_panel_dev;
        g_touch_v2_panel_dev = dev;
        g_touch_v2_panel_x_min = dev->absinfo[ABS_MT_POSITION_X].minimum;
        g_touch_v2_panel_x_max = dev->absinfo[ABS_MT_POSITION_X].maximum;
        g_touch_v2_panel_y_min = dev->absinfo[ABS_MT_POSITION_Y].minimum;
        g_touch_v2_panel_y_max = dev->absinfo[ABS_MT_POSITION_Y].maximum;
        WRITE_ONCE(g_touch_v2_panel_ready, true);
        if (old) {
            if (g_touch_v2_retired_count < TOUCH_V2_RETIRED_MAX) {
                g_touch_v2_retired[g_touch_v2_retired_count++] = old;
                schedule_put = true;
            }
            /* 退役数组满：极端情况下宁可泄漏一次设备引用，也不能在
             * kprobe 上下文 put_device（可能睡眠）。 */
        }
    }
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    if (schedule_put && READ_ONCE(g_touch_v2_work_initialized))
        schedule_work(&g_touch_v2_put_work);
}

static int touch_v2_input_event_pre(struct kprobe *p, struct pt_regs *regs)
{
    struct input_dev *dev = (struct input_dev *)regs->regs[0];
    unsigned int type = (unsigned int)regs->regs[1];
    unsigned int code = (unsigned int)regs->regs[2];

    /* 只记录真实触摸选中的槽位；注入帧里的 SLOT 事件（injecting=1）不能
     * 覆盖它，否则还原时就还原到虚拟槽了。 */
    if (!READ_ONCE(g_touch_v2_injecting) && type == EV_ABS &&
        code == ABS_MT_SLOT)
        g_touch_v2_real_slot = (int)regs->regs[3];

    if (type == EV_SYN && code == SYN_REPORT && touch_v2_is_touchscreen(dev)) {
        touch_v2_cache_panel(dev);
        if (!touch_v2_flush_inline(dev))
            touch_v2_schedule_flush(dev);
    }
    return 0;
}

static int touch_v2_input_inject_event_pre(struct kprobe *p,
                                           struct pt_regs *regs)
{
    struct input_handle *handle =
        (struct input_handle *)regs->regs[0];
    unsigned int type = (unsigned int)regs->regs[1];
    unsigned int code = (unsigned int)regs->regs[2];

    /* input_inject_event 会被任意 input handler 触发，不能不做触屏检查就
     * 缓存量程：否则无关设备（按键/手柄/虚拟输入）的事件会抢占 panel_dev，
     * 让内核自瞄拿到错误设备甚至 0 量程。 */
    if (handle && type == EV_SYN && code == SYN_REPORT &&
        touch_v2_is_touchscreen(handle->dev)) {
        touch_v2_cache_panel(handle->dev);
        if (!touch_v2_flush_inline(handle->dev))
            touch_v2_schedule_flush(handle->dev);
    }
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

    /* Real panel drivers report through input_event(), so that probe is the
     * required clock for this backend. input_inject_event() is supplemental;
     * accepting it alone would report init success but never drain hardware
     * touch frames on normal devices. */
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
    return 0;
}

long touch_v2_init(void)
{
    int ret;

    mutex_lock(&g_touch_v2_init_lock);
    if (!g_touch_v2_work_initialized) {
        INIT_WORK(&g_touch_v2_flush_work, touch_v2_flush_workfn);
        INIT_WORK(&g_touch_v2_put_work, touch_v2_put_workfn);
        g_touch_v2_work_initialized = true;
    }
    if (!g_touch_v2_batch) {
        g_touch_v2_batch = kcalloc(TOUCH_V2_MAX_EVENTS,
                                   sizeof(*g_touch_v2_batch), GFP_KERNEL);
        if (!g_touch_v2_batch) {
            mutex_unlock(&g_touch_v2_init_lock);
            return -ENOMEM;
        }
    }
    ret = touch_v2_register_hooks_locked();
    mutex_unlock(&g_touch_v2_init_lock);
    if (ret == 0)
        WRITE_ONCE(g_touch_v2_initialized, true);
    return ret;
}

long touch_v2_event(void __user *arg)
{
    struct touch_event_req req;
    unsigned long flags;
    int ret;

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
    return 0;
}

/* 进程上下文（aim.c 的 kthread）直接往事件池里排一次虚拟触摸，复用
 * touch_v2_event() 的 queue_*_locked 路径，不经过用户拷贝。未初始化返回
 * -EAGAIN，让 aim_status.last_errno 能反映"后端还没准备好"。
 *
 * AIM_BACKEND_V2 是默认后端：事件池最终会被 kprobe 的 SYN_REPORT flush 或
 * touch_v2_kick() 排的 work 投递到真实触摸屏。 */
long touch_v2_inject(int slot, int x, int y, int down)
{
    unsigned long flags;

    if (!READ_ONCE(g_touch_v2_initialized))
        return -EAGAIN;
    if (slot < 0 || slot >= TOUCH_V2_MAX_SLOTS)
        return -EINVAL;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (down)
        touch_v2_queue_down_locked(slot, x, y);
    else
        touch_v2_queue_up_locked(slot);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    return 0;
}

/* 把事件池交给 flush work：没有真实触摸帧（因此没有 SYN_REPORT）时由
 * aim.c 主动踢一次，否则池里的 down/up 要等到下一次真实触摸才被投递。
 * flush_workfn 末尾总会补一个 SYN_REPORT，所以即使源事件里没有 SYN 也会
 * 正确结束一帧。拿一份设备引用交给 work，work 里 put_device。 */
void touch_v2_kick(void)
{
    struct input_dev *dev;
    unsigned long flags;

    if (!READ_ONCE(g_touch_v2_initialized) || !g_touch_v2_work_initialized)
        return;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (!g_touch_v2_event_count || g_touch_v2_work_queued) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    dev = g_touch_v2_panel_dev ? g_touch_v2_panel_dev : g_touch_v2_deliver_dev;
    if (!dev) {
        spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
        return;
    }
    get_device(&dev->dev);
    g_touch_v2_deliver_dev = dev;
    g_touch_v2_work_queued = true;
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    schedule_work(&g_touch_v2_flush_work);
}

/* 返回从触屏 absinfo 缓存下来的 raw 量程；未识别到触屏/未初始化返回 false。 */
bool touch_v2_panel_range(int *xmin, int *xmax, int *ymin, int *ymax)
{
    int ax_min, ax_max, ay_min, ay_max;

    if (!xmin || !xmax || !ymin || !ymax)
        return false;
    if (!READ_ONCE(g_touch_v2_initialized) || !READ_ONCE(g_touch_v2_panel_ready))
        return false;

    /* 缓存值第一次写入后不再改写，读取无需加锁。 */
    ax_min = READ_ONCE(g_touch_v2_panel_x_min);
    ax_max = READ_ONCE(g_touch_v2_panel_x_max);
    ay_min = READ_ONCE(g_touch_v2_panel_y_min);
    ay_max = READ_ONCE(g_touch_v2_panel_y_max);

    if (ax_max <= ax_min || ay_max <= ay_min)
        return false;

    *xmin = ax_min;
    *xmax = ax_max;
    *ymin = ay_min;
    *ymax = ay_max;
    return true;
}

void touch_v2_release_all(void)
{
    unsigned long flags;
    int i;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    for (i = 0; i < TOUCH_V2_MAX_SLOTS; ++i)
        touch_v2_queue_up_locked(i);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);

    /* 池里现在只剩 up 事件：没有真实 SYN_REPORT 也要主动下发，否则虚拟手指会粘在屏幕上，
     * touch_v2_has_pending_events() 也永远为真导致模块无法卸载。
     * 未初始化/没有触屏设备时 kick 内部会安全返回。 */
    touch_v2_kick();

    /* kick 在没有投递设备时会安全返回：这些 up 从没下发到任何设备（模块加载后
     * 用户一直没碰真实屏幕），留着会让 touch_v2_has_pending_events() 恒真、
     * 挡住模块卸载。这里直接丢弃；真有在途 work 时不动，交给 workfn 投递。 */
    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    if (!g_touch_v2_work_queued && !g_touch_v2_deliver_dev) {
        g_touch_v2_event_count = 0;
        memset(g_touch_v2_slot_active, 0, sizeof(g_touch_v2_slot_active));
        touch_v2_reset_pos_idx_locked();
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

void touch_v2_exit(void)
{
    struct input_dev *dev;
    struct input_dev *panel_dev;
    struct input_dev *retired[TOUCH_V2_RETIRED_MAX];
    int retired_count;
    int i;
    unsigned long flags;

    WRITE_ONCE(g_touch_v2_initialized, false);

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

    if (g_touch_v2_work_initialized) {
        /* release_all 排进 work 的抬手事件必须真正投递出去，否则设备侧合成
         * 手指可能停在按下状态；flush 之后再 cancel 确保不再有新排队。 */
        flush_work(&g_touch_v2_flush_work);
        cancel_work_sync(&g_touch_v2_flush_work);
    }
    if (g_touch_v2_work_initialized)
        cancel_work_sync(&g_touch_v2_put_work);

    kfree(g_touch_v2_batch);
    g_touch_v2_batch = NULL;

    spin_lock_irqsave(&g_touch_v2_pool_lock, flags);
    dev = g_touch_v2_deliver_dev;
    panel_dev = g_touch_v2_panel_dev;
    retired_count = g_touch_v2_retired_count;
    for (i = 0; i < retired_count; ++i) {
        retired[i] = g_touch_v2_retired[i];
        g_touch_v2_retired[i] = NULL;
    }
    g_touch_v2_retired_count = 0;
    g_touch_v2_deliver_dev = NULL;
    g_touch_v2_panel_dev = NULL;
    g_touch_v2_work_queued = false;
    g_touch_v2_injecting = false;
    g_touch_v2_real_slot = 0;
    g_touch_v2_event_count = 0;
    memset(g_touch_v2_slot_active, 0, sizeof(g_touch_v2_slot_active));
    touch_v2_reset_pos_idx_locked();
    WRITE_ONCE(g_touch_v2_panel_ready, false);
    spin_unlock_irqrestore(&g_touch_v2_pool_lock, flags);
    if (dev)
        put_device(&dev->dev);
    if (panel_dev)
        put_device(&panel_dev->dev);
    /* 退役数组里的旧触屏设备只能在这里（进程上下文）释放，卸载时别泄漏引用。 */
    for (i = 0; i < retired_count; ++i)
        put_device(&retired[i]->dev);
}
