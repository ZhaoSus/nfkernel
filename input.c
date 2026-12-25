#define pr_fmt(fmt) fmt
#include "dfm_log.h"

#include <linux/bitops.h>
#include <linux/compiler.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kprobes.h>
#include <linux/mutex.h>
#include <linux/ptrace.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include "abi.h"
#include "input.h"
#include "touch_v2.h"

/* 极老的内核头文件可能没把 input-event-codes.h 暴露出来；SYN_DROPPED 的
 * uapi 值是固定 3，兜底定义不影响真实内核路径。 */
#ifndef SYN_DROPPED
#define SYN_DROPPED 3
#endif

/*
 * 内核输入模块（KINPUT）：捕获触摸屏手指状态与音量键，发布给用户态。
 *
 * 与 touch_v2.c 的 input_event kprobe 共存：kprobe 允许同一符号挂多个
 * pre_handler，两边都只读 regs 且返回 0，互不修改。touch_v2/aim 注入回放的
 * 事件同样要走 input_event，所以这里按 tracking_id >= 666 过滤虚拟手指，
 * 否则内核自瞄注入会拖动用户态菜单光标。
 *
 * kprobe 上下文禁止 copy_to_user/kmalloc/睡眠：handler 里只做自旋锁保护下的
 * 整数状态更新，copy_to_user 全部留到进程上下文的 kinput_state_ioctl()。
 */

/* touch.c TOUCH_CUSTOM_TRACKING_BASE 与 touch_v2.c TOUCH_V2_TRACKING_BASE
 * 都是 666；tracking_id 大于等于它的手指一定是内核自瞄注入的虚拟手指。 */
#define KINPUT_VIRTUAL_TRACKING_BASE 666

/* 触摸协议模式：0 = 非触屏，1 = MT 协议，2 = 单点协议回退 */
#define KINPUT_MODE_MT     1
#define KINPUT_MODE_SINGLE 2

static DEFINE_SPINLOCK(g_kinput_lock);
static DEFINE_MUTEX(g_kinput_init_lock);

/* 发布快照：kinput_state_ioctl() 只读拷贝它；只在锁内整份更新。 */
static struct kinput_state g_kinput_pub;
/* 工作副本：kprobe 按事件持续更新，SYN_REPORT 时过滤虚拟手指后提交。 */
static struct kinput_state g_kinput_work;
/* 当前 ABS_MT_SLOT；MT 协议下坐标事件都落到 fingers[g_kinput_cur_slot]。 */
static int g_kinput_cur_slot;
/* 音量键环形队列：保存最近 KINPUT_MAX_KEYS 条，key_seq 单调递增。 */
static struct kinput_key g_kinput_key_ring[KINPUT_MAX_KEYS];
static unsigned int g_kinput_key_head;
static unsigned int g_kinput_key_count;
static unsigned int g_kinput_key_seq;
/* 每次提交 +1，用户态据此判断快照是否有更新。 */
static unsigned int g_kinput_seq;
/* kinput_state_ioctl 懒初始化冷却时间戳（jiffies，0 = 还没试过）。 */
static unsigned long g_kinput_last_init_try;
/* 本帧是否有需要提交的变化（真实手指或音量键）。 */
static bool g_kinput_dirty;
static bool g_kinput_initialized;
/* 每个槽位是否已经收到过坐标事件。tracking_id 按下与 POSITION_X/Y 可能
 * 不在同一个 SYN_REPORT 里，甚至跨帧；这期间发布 (0,0) 会让用户态把手指
 * 画到左上角。提交时把还没有坐标的按下手指发布成 x=y=-1 作哨兵（真实
 * abs 坐标不可能为负），用户态据此跳过坐标更新。 */
static bool g_kinput_coord_seen[KINPUT_MAX_FINGERS];
/* 触摸屏 raw 量程缓存，只由第一次识别到触屏的事件填充。 */
static bool g_kinput_panel_ready;
/* 识别到的触屏协议（1=MT 2=单点）与「只打一次日志」标记，真机排查用。 */
static int g_kinput_dev_mode;
static bool g_kinput_bound_logged;
static int g_kinput_panel_x_min;
static int g_kinput_panel_x_max;
static int g_kinput_panel_y_min;
static int g_kinput_panel_y_max;

static struct kprobe g_kinput_input_event_kp;
static bool g_kinput_registered;
/* 绑定的触屏设备（只认第一台）。多触屏/笔/外接屏共用同一份工作副本与
 * g_kinput_cur_slot，混用会互相踩槽产生幽灵手指，所以后面来的设备一律忽略。
 * 只比较指针、不解引用；模块卸载时 kprobe 已注销，不存在悬空访问。 */
static struct input_dev *g_kinput_dev;

/* 0 = 非触屏设备，1 = MT 多点协议，2 = 单点协议回退。 */
static int kinput_touch_mode(struct input_dev *dev)
{
    if (!dev)
        return 0;
    if (!test_bit(EV_ABS, dev->evbit))
        return 0;
    /* 真机 BUG 修复（菜单点不动）：旧判据要求
     *   ABS_MT_SLOT + TRACKING_ID + POSITION_X/Y + EV_KEY + (BTN_TOUCH||BTN_TOOL_FINGER)
     * 全部具备。部分机型（高版本 GKI 的 vendor 触屏驱动、外接触屏、少数只报
     * BTN_TOOL_FINGER 的驱动）缺 EV_KEY/BTN_*，甚至单点驱动不报 ABS_MT_SLOT，
     * 严格判据会让 input.c 完全认不出触屏 → 用户态永远收不到手指 → 菜单点不动。
     * 现在只要求「MT 坐标 + TRACKING_ID」：handler 靠 TRACKING_ID 判按下/抬起，
     * 没有 SLOT 的驱动所有事件都落隐式 slot 0（kinput_apply_abs 已支持）。
     * 注意：判据比 touch_v2 宽，个别设备可能出现「菜单能用、内核自瞄缺量程」，
     * 那种情况 dmesg 里能看到 kinput bound 日志。 */
    if (test_bit(ABS_MT_TRACKING_ID, dev->absbit) &&
        test_bit(ABS_MT_POSITION_X, dev->absbit) &&
        test_bit(ABS_MT_POSITION_Y, dev->absbit))
        return KINPUT_MODE_MT;
    /* 单点协议回退：必须整套 ABS_X/Y + BTN_TOUCH，否则无法判按下。 */
    if (test_bit(ABS_X, dev->absbit) && test_bit(ABS_Y, dev->absbit) &&
        test_bit(EV_KEY, dev->evbit) && test_bit(BTN_TOUCH, dev->keybit))
        return KINPUT_MODE_SINGLE;
    return 0;
}

/* 调用者持 g_kinput_lock；量程同时写发布快照，用户态即使还没等到 SYN_REPORT
 * 也能读到 panel_*。 */
static void kinput_cache_panel_locked(struct input_dev *dev, int mode)
{
    int x_min, x_max, y_min, y_max;

    if (g_kinput_panel_ready)
        return;
    if (mode == KINPUT_MODE_MT) {
        x_min = dev->absinfo[ABS_MT_POSITION_X].minimum;
        x_max = dev->absinfo[ABS_MT_POSITION_X].maximum;
        y_min = dev->absinfo[ABS_MT_POSITION_Y].minimum;
        y_max = dev->absinfo[ABS_MT_POSITION_Y].maximum;
    } else {
        x_min = dev->absinfo[ABS_X].minimum;
        x_max = dev->absinfo[ABS_X].maximum;
        y_min = dev->absinfo[ABS_Y].minimum;
        y_max = dev->absinfo[ABS_Y].maximum;
    }
    if (x_max <= x_min || y_max <= y_min)
        return;
    g_kinput_panel_x_min = x_min;
    g_kinput_panel_x_max = x_max;
    g_kinput_panel_y_min = y_min;
    g_kinput_panel_y_max = y_max;
    g_kinput_pub.panel_x_min = x_min;
    g_kinput_pub.panel_x_max = x_max;
    g_kinput_pub.panel_y_min = y_min;
    g_kinput_pub.panel_y_max = y_max;
    g_kinput_panel_ready = true;
    g_kinput_dev_mode = mode;
}

static void kinput_push_key_locked(unsigned int code, int value)
{
    struct kinput_key *slot = &g_kinput_key_ring[g_kinput_key_head];

    slot->code = (int32_t)code;
    slot->value = value;
    slot->seq = ++g_kinput_key_seq;
    g_kinput_key_head = (g_kinput_key_head + 1) % KINPUT_MAX_KEYS;
    if (g_kinput_key_count < KINPUT_MAX_KEYS)
        g_kinput_key_count++;
    g_kinput_dirty = true;
}

/* 调用者持 g_kinput_lock。MT 协议按 slot 更新；虚拟手指只记录不置 dirty。 */
static void kinput_apply_abs_locked(unsigned int code, int value, int mode)
{
    struct kinput_finger *f;
    int slot;

    if (mode == KINPUT_MODE_SINGLE) {
        f = &g_kinput_work.fingers[0];
        if (code == ABS_X) {
            f->slot = 0;
            f->x = value;
            g_kinput_coord_seen[0] = true;
            if (f->down && !f->virtual_finger)
                g_kinput_dirty = true;
        } else if (code == ABS_Y) {
            f->slot = 0;
            f->y = value;
            g_kinput_coord_seen[0] = true;
            if (f->down && !f->virtual_finger)
                g_kinput_dirty = true;
        }
        return;
    }

    switch (code) {
    case ABS_MT_SLOT:
        if (value >= 0 && value < (int)KINPUT_MAX_FINGERS)
            g_kinput_cur_slot = value;
        else
            /* 槽位越界（驱动 slot 上限 > KINPUT_MAX_FINGERS，或 touch_v2 归还的
             * real_slot 越界）：置无效，后续 TRACKING_ID/POSITION 全部丢弃，
             * 避免把事件写到残留槽位上造成串槽/幽灵手指。 */
            g_kinput_cur_slot = -1;
        break;
    case ABS_MT_TRACKING_ID:
        slot = g_kinput_cur_slot;
        if (slot < 0 || slot >= (int)KINPUT_MAX_FINGERS)
            break;
        f = &g_kinput_work.fingers[slot];
        if (value < 0) {
            bool was_real = f->down && !f->virtual_finger;

            f->down = 0;
            f->virtual_finger = 0;
            g_kinput_coord_seen[slot] = false;
            if (was_real)
                g_kinput_dirty = true;
        } else {
            f->slot = slot;
            /* 内核自瞄注入的虚拟手指固定是「先 ABS_MT_SLOT=slot，紧接着
             * TRACKING_ID=666+slot」；只看 value>=666 会把真实手指误判：
             * 标准 input-mt 驱动的 tracking_id 每按一次加 1，累计 666 次
             * 之后真实 id 全部 >=666，菜单会永久点不动（用户态收到的
             * finger_count 恒为 0）。这里要求值域与当前槽位互证；真实
             * 手指恰好 id=666+槽位属于可忽略的偶合，最多丢一次点击，
             * 抬手后自动恢复。 */
            if ((unsigned int)value >=
                    (unsigned int)KINPUT_VIRTUAL_TRACKING_BASE &&
                (unsigned int)value <
                    (unsigned int)KINPUT_VIRTUAL_TRACKING_BASE +
                        (unsigned int)KINPUT_MAX_FINGERS &&
                slot == (int)((unsigned int)value -
                              (unsigned int)KINPUT_VIRTUAL_TRACKING_BASE)) {
                f->down = 0;
                f->virtual_finger = 1;
            } else {
                f->down = 1;
                f->virtual_finger = 0;
                g_kinput_coord_seen[slot] = false;
                g_kinput_dirty = true;
            }
        }
        break;
    case ABS_MT_POSITION_X:
        if (g_kinput_cur_slot < 0 || g_kinput_cur_slot >= (int)KINPUT_MAX_FINGERS)
            break;
        f = &g_kinput_work.fingers[g_kinput_cur_slot];
        f->x = value;
        g_kinput_coord_seen[g_kinput_cur_slot] = true;
        if (f->down && !f->virtual_finger)
            g_kinput_dirty = true;
        break;
    case ABS_MT_POSITION_Y:
        if (g_kinput_cur_slot < 0 || g_kinput_cur_slot >= (int)KINPUT_MAX_FINGERS)
            break;
        f = &g_kinput_work.fingers[g_kinput_cur_slot];
        f->y = value;
        g_kinput_coord_seen[g_kinput_cur_slot] = true;
        if (f->down && !f->virtual_finger)
            g_kinput_dirty = true;
        break;
    default:
        break;
    }
}

/* 单点协议回退：BTN_TOUCH 决定 slot 0 是否按下。 */
static void kinput_apply_btn_locked(int value, int mode)
{
    struct kinput_finger *f;

    if (mode != KINPUT_MODE_SINGLE)
        return;
    f = &g_kinput_work.fingers[0];
    f->slot = 0;
    f->down = value ? 1 : 0;
    f->virtual_finger = 0;
    if (!value)
        g_kinput_coord_seen[0] = false;
    g_kinput_dirty = true;
}

/* SYN_REPORT：把工作副本过滤后提交到发布快照（用户态只看到真实手指）。 */
static void kinput_commit(void)
{
    unsigned long flags;
    unsigned int i, count, kc, idx;

    spin_lock_irqsave(&g_kinput_lock, flags);
    if (!g_kinput_dirty) {
        spin_unlock_irqrestore(&g_kinput_lock, flags);
        return;
    }
    count = 0;
    for (i = 0; i < KINPUT_MAX_FINGERS; i++) {
        const struct kinput_finger *f = &g_kinput_work.fingers[i];

        if (!f->down || f->virtual_finger)
            continue;
        g_kinput_pub.fingers[count] = *f;
        g_kinput_pub.fingers[count].slot = (int32_t)i;
        g_kinput_pub.fingers[count].virtual_finger = 0;
        if (!g_kinput_coord_seen[i]) {
            g_kinput_pub.fingers[count].x = -1;
            g_kinput_pub.fingers[count].y = -1;
        }
        count++;
    }
    /* 发布快照是紧凑的：count 变小时必须清零尾部旧条目，否则用户态遍历整个
     * fingers[] 时会读到上一次残留的 down=1 手指（幽灵手指：鼠标按下状态
     * 永不释放、菜单第一次点击后就不能再点）。 */
    for (i = count; i < KINPUT_MAX_FINGERS; i++)
        memset(&g_kinput_pub.fingers[i], 0, sizeof(g_kinput_pub.fingers[i]));
    g_kinput_pub.abi_version = KINPUT_ABI_VERSION;
    g_kinput_pub.finger_count = (int32_t)count;
    g_kinput_pub.seq = ++g_kinput_seq;
    if (g_kinput_panel_ready) {
        g_kinput_pub.panel_x_min = g_kinput_panel_x_min;
        g_kinput_pub.panel_x_max = g_kinput_panel_x_max;
        g_kinput_pub.panel_y_min = g_kinput_panel_y_min;
        g_kinput_pub.panel_y_max = g_kinput_panel_y_max;
    }
    kc = g_kinput_key_count;
    if (kc > KINPUT_MAX_KEYS)
        kc = KINPUT_MAX_KEYS;
    for (i = 0; i < kc; i++) {
        idx = (g_kinput_key_head + KINPUT_MAX_KEYS - kc + i) %
              KINPUT_MAX_KEYS;
        g_kinput_pub.keys[i] = g_kinput_key_ring[idx];
    }
    g_kinput_pub.key_count = (int32_t)kc;
    g_kinput_pub.key_seq = g_kinput_key_seq;
    g_kinput_dirty = false;
    spin_unlock_irqrestore(&g_kinput_lock, flags);
}

static int kinput_input_event_pre(struct kprobe *p, struct pt_regs *regs)
{
    struct input_dev *dev;
    unsigned int type, code;
    int value, mode;
    unsigned long flags;

    (void)p;
    if (!READ_ONCE(g_kinput_initialized))
        return 0;
    /* Touch Aim V2 replays its events synchronously through input_event()
     * on the emitting CPU.  Those events (including BTN_TOUCH and SYN_REPORT
     * we synthesize) must never enter the real-finger snapshot.  The flag is
     * per-CPU so a real touch on another CPU is still published, and the old
     * tracking-id filter below stays for V1/touch.c's 666+ slots. */
    if (touch_v2_is_injecting())
        return 0;

    dev = (struct input_dev *)regs->regs[0];
    type = (unsigned int)regs->regs[1];
    code = (unsigned int)regs->regs[2];
    value = (int)regs->regs[3];

    /* 事件缓冲溢出时内核发 SYN_DROPPED 并丢弃后续一段事件：必须清空工作副本，
     * 否则菜单手指状态与真实触摸永久失步（指针卡住/一直按着/第一次点击后失效）。
     * 清零只在自旋锁里做整数操作，kprobe 上下文安全。resync 之后驱动还会正常
     * 发 SYN_REPORT，commit 会把"无手指"发布出去。 */
    if (type == EV_SYN && code == SYN_DROPPED) {
        /* 只有触屏设备的 SYN_DROPPED 与菜单手指状态有关。手柄/按键等其它
         * 输入设备丢帧时不能清掉真实触摸状态，否则菜单拖拽会中途松手。 */
        if (kinput_touch_mode(dev) == 0)
            return 0;
        spin_lock_irqsave(&g_kinput_lock, flags);
        if (g_kinput_dev && dev != g_kinput_dev) {
            spin_unlock_irqrestore(&g_kinput_lock, flags);
            return 0;
        }
        memset(g_kinput_work.fingers, 0, sizeof(g_kinput_work.fingers));
        /* Drop stale coordinate-valid bits too: after SYN_DROPPED a resync
         * frame may report BTN_TOUCH before ABS_X/Y, and keeping the old
         * coord_seen bit would publish a phantom (0,0) tap. */
        memset(g_kinput_coord_seen, 0, sizeof(g_kinput_coord_seen));
        g_kinput_work.finger_count = 0;
        g_kinput_cur_slot = 0;
        g_kinput_dirty = true;
        spin_unlock_irqrestore(&g_kinput_lock, flags);
        return 0;
    }

    if (type == EV_SYN && code == SYN_REPORT) {
        kinput_commit();
        return 0;
    }

    /* 音量键与触屏无关：任何输入设备上的 114/115 都压入环形队列。 */
    if (type == EV_KEY &&
        (code == KEY_VOLUMEUP || code == KEY_VOLUMEDOWN)) {
        spin_lock_irqsave(&g_kinput_lock, flags);
        kinput_push_key_locked(code, value);
        spin_unlock_irqrestore(&g_kinput_lock, flags);
        return 0;
    }

    mode = kinput_touch_mode(dev);
    if (mode == 0)
        return 0;
    /* 只认第一台触屏：多台满足判据的设备（主屏+外接/笔/虚拟输入）共用同一份
     * 工作副本和当前槽位，混用会互相踩槽。绑定后本模块生命周期内不切换；
     * 设备休眠唤醒被重新注册成新 input_dev 时保持旧绑定（重载模块可重绑）。 */
    spin_lock_irqsave(&g_kinput_lock, flags);
    /* Binding is first-wins and must be decided under the same lock that
     * protects the shared work copy.  Two touchscreen devices can deliver
     * their first events concurrently on different CPUs. */
    if (!g_kinput_dev)
        g_kinput_dev = dev;
    else if (dev != g_kinput_dev) {
        spin_unlock_irqrestore(&g_kinput_lock, flags);
        return 0;
    }
    if (!g_kinput_panel_ready)
        kinput_cache_panel_locked(dev, mode);
    if (type == EV_ABS)
        kinput_apply_abs_locked(code, value, mode);
    else if (type == EV_KEY && code == BTN_TOUCH)
        kinput_apply_btn_locked(value, mode);
    spin_unlock_irqrestore(&g_kinput_lock, flags);
    return 0;
}

long kinput_init(void)
{
    int ret;

    mutex_lock(&g_kinput_init_lock);
    if (g_kinput_registered) {
        mutex_unlock(&g_kinput_init_lock);
        return 0;
    }
    /* 冷却必须在 init 锁内判断/记录。否则并发首调时 A 刚记下时间戳、尚未完成
     * register_kprobe()，B 会因冷却跳过初始化并误报第一次调用失败。 */
    if (g_kinput_last_init_try &&
        !time_after(jiffies, g_kinput_last_init_try + 5 * HZ)) {
        mutex_unlock(&g_kinput_init_lock);
        return -EAGAIN;
    }
    WRITE_ONCE(g_kinput_last_init_try, jiffies ? jiffies : 1);

    memset(&g_kinput_work, 0, sizeof(g_kinput_work));
    memset(&g_kinput_pub, 0, sizeof(g_kinput_pub));
    memset(g_kinput_key_ring, 0, sizeof(g_kinput_key_ring));
    memset(g_kinput_coord_seen, 0, sizeof(g_kinput_coord_seen));
    g_kinput_pub.abi_version = KINPUT_ABI_VERSION;
    g_kinput_cur_slot = 0;
    g_kinput_key_head = 0;
    g_kinput_key_count = 0;
    g_kinput_key_seq = 0;
    g_kinput_seq = 0;
    g_kinput_dirty = false;
    g_kinput_panel_ready = false;
    g_kinput_panel_x_min = 0;
    g_kinput_panel_x_max = 0;
    g_kinput_panel_y_min = 0;
    g_kinput_panel_y_max = 0;
    g_kinput_dev_mode = 0;
    g_kinput_bound_logged = false;
    g_kinput_dev = NULL;

    memset(&g_kinput_input_event_kp, 0, sizeof(g_kinput_input_event_kp));
    g_kinput_input_event_kp.symbol_name = "input_event";
    g_kinput_input_event_kp.pre_handler = kinput_input_event_pre;
    ret = register_kprobe(&g_kinput_input_event_kp);
    if (ret) {
        dfm_warn("register input_event kprobe failed: %d\n", ret);
        mutex_unlock(&g_kinput_init_lock);
        return ret;
    }
    g_kinput_registered = true;
    WRITE_ONCE(g_kinput_initialized, true);
    dfm_info("kinput ready (input_event kprobe)\n");
    mutex_unlock(&g_kinput_init_lock);
    return 0;
}

void kinput_exit(void)
{
    unsigned long flags;

    mutex_lock(&g_kinput_init_lock);
    if (g_kinput_registered) {
        WRITE_ONCE(g_kinput_initialized, false);
        unregister_kprobe(&g_kinput_input_event_kp);
        g_kinput_registered = false;
    }
    /* 退出时清状态，避免模块重载前残留旧手指/旧按键。 */
    spin_lock_irqsave(&g_kinput_lock, flags);
    memset(&g_kinput_work, 0, sizeof(g_kinput_work));
    memset(&g_kinput_pub, 0, sizeof(g_kinput_pub));
    memset(g_kinput_key_ring, 0, sizeof(g_kinput_key_ring));
    memset(g_kinput_coord_seen, 0, sizeof(g_kinput_coord_seen));
    g_kinput_pub.abi_version = KINPUT_ABI_VERSION;
    g_kinput_cur_slot = 0;
    g_kinput_key_head = 0;
    g_kinput_key_count = 0;
    g_kinput_key_seq = 0;
    g_kinput_seq = 0;
    g_kinput_dirty = false;
    g_kinput_panel_ready = false;
    g_kinput_panel_x_min = 0;
    g_kinput_panel_x_max = 0;
    g_kinput_panel_y_min = 0;
    g_kinput_panel_y_max = 0;
    g_kinput_dev_mode = 0;
    g_kinput_bound_logged = false;
    g_kinput_dev = NULL;
    spin_unlock_irqrestore(&g_kinput_lock, flags);
    mutex_unlock(&g_kinput_init_lock);
}

/* 进程上下文：把最近一次提交的输入快照拷给用户态。 */
long kinput_state_ioctl(void __user *arg)
{
    struct kinput_state st;
    unsigned long flags;

    if (!arg)
        return -EINVAL;
    /* kinput_init 失败被 main.c 的 (void) 吞掉（可选功能）：这里必须明确报错，
     * 否则用户态只校验 abi_version 会看到一份"成功"的空快照（0 手指、panel 全 0），
     * 表现为菜单点不动却没有任何错误可查。 */
    if (!READ_ONCE(g_kinput_initialized)) {
        /* main.c 用 (void)kinput_init() 调它：注册失败只打一行 warn、模块照样
         * 加载成功，于是这个功能以前就永久不可用了。在 ioctl 的进程上下文里
         * 懒重试一次（5 秒冷却由 kinput_init() 在初始化锁内统一控制），mod_init
         * 阶段的一次偶发失败可以自愈；真注册不上（符号缺失）则冷却后仍报 -ENODEV。 */
        (void)kinput_init();
        if (!READ_ONCE(g_kinput_initialized))
            return -ENODEV;
    }
    spin_lock_irqsave(&g_kinput_lock, flags);
    st = g_kinput_pub;
    st.abi_version = KINPUT_ABI_VERSION;
    spin_unlock_irqrestore(&g_kinput_lock, flags);
    if (copy_to_user(arg, &st, sizeof(st)))
        return -EFAULT;
    /* 只打一次：真机排查「菜单点不动」先看 dmesg 里这行 —— 有它说明 kprobe 已经
     * 识别到触屏并缓存了量程；没有它说明 input_event kprobe 根本没看到触屏事件
     * （input 模块没加载，或该机型驱动不上报 MT_TRACKING_ID/MT_POSITION）。 */
    if (!READ_ONCE(g_kinput_bound_logged) && READ_ONCE(g_kinput_panel_ready)) {
        WRITE_ONCE(g_kinput_bound_logged, true);
        dfm_info("kinput: touchscreen bound mode=%d panel x %d..%d y %d..%d\n",
                 READ_ONCE(g_kinput_dev_mode), st.panel_x_min, st.panel_x_max,
                 st.panel_y_min, st.panel_y_max);
    }
    return 0;
}
