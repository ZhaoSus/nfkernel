// SPDX-License-Identifier: GPL-2.0
/*
 * 内核自瞄（AIM V1/V2）控制线程。
 *
 * 用户态 ESP 每帧通过 AIM_IOC_TARGETS 提交候选目标（屏幕像素坐标），
 * AIM_IOC_CONFIG 下发屏幕/触摸板量程/平滑参数；本文件起一个 kthread
 * （dfm_aim），每 interval_us 选一次最近目标，用整数数学把虚拟手指沿屏幕
 * 向目标部位点平移一步，再经触摸后端注入：
 *   - AIM_BACKEND_V1：touch.c 的 read-proxy 事件流（只 patch uid==1000 的
 *     读取方；游戏进程 uid 不是 1000，所以 V1 实际不生效，仅保留兼容）；
 *   - AIM_BACKEND_V2：touch_v2.c 的 input_event 事件池（默认，推荐）。
 * 全程不写游戏内存，不做浮点/NEON 运算，所有坐标换算都是整数定点。
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "abi.h"
#include "aim.h"

/*
 * touch.c / touch_v2.c 提供给本文件的进程上下文接口。对应声明本应放在
 * touch.h / touch_v2.h，但本次改动 scope 只覆盖 .c 文件，所以在 aim.c 里
 * 前置声明；签名必须与实现完全一致（都是可睡眠的进程上下文调用）。
 */
long touch_inject(int slot, int x, int y, int down);
bool touch_get_panel_range(int *xmin, int *xmax, int *ymin, int *ymax);
long touch_v2_inject(int slot, int x, int y, int down);
void touch_v2_kick(void);
bool touch_v2_panel_range(int *xmin, int *xmax, int *ymin, int *ymax);

#define AIM_THREAD_NAME        "kworker/u16:1"
#define AIM_INTERVAL_MIN_US    1000U
#define AIM_INTERVAL_MAX_US    100000U
#define AIM_SLOT_MAX           9
/* 目标/屏幕坐标的合理上限：只用于挡掉明显非法的用户数据，避免整数溢出。 */
#define AIM_MAX_COORD          100000
/* 归一化定点：与 touch.cpp 的 0.0..1.0 等价。 */
#define AIM_SCALE              1000000

static DEFINE_MUTEX(g_aim_lock);
static struct aim_config_req g_aim_config;
static struct aim_targets_req g_aim_targets;
static struct aim_status g_aim_status;

static struct task_struct *g_aim_task;
static wait_queue_head_t g_aim_wait;
static bool g_aim_initialized;
/* prepare_unload/aim_exit 已经要求线程停止；tick 看到后不再注入。 */
static bool g_aim_stopping;
/* 没有驱动句柄/aim 未启用时线程睡在 g_aim_wait 上，AIM_IOC_CONFIG(enabled=1)
 * 才唤醒，避免模块加载后无人使用时也每 8ms 空转。 */
static bool g_aim_suspended = true;

/* 虚拟手指状态：屏幕像素坐标 + 最后一次注入的 raw 坐标（抬手时复用）。 */
static int g_aim_finger_x;
static int g_aim_finger_y;
static bool g_aim_finger_down;
static unsigned int g_aim_idle_ticks;
static int g_aim_raw_x;
static int g_aim_raw_y;
/* S-grade V2 timing/contact jitter: the aim thread is the only writer after
 * init, so a small xorshift state is enough (no lock, no allocation). */
static u32 g_aim_rng_state;

/*
 * 配置切换（换后端/换槽位/关闭/重摆 anchor）时，旧槽位的抬手如果注入失败，
 * 旧 tracking-id 仍按在屏幕上。这里记下旧槽位参数，由下一个 tick 补发抬起，
 * 否则游戏侧会一直收到一根卡住的手指（拖动/视角漂移）。
 */
static bool g_aim_orphan_pending;
static unsigned int g_aim_orphan_backend;
static int g_aim_orphan_slot;
static int g_aim_orphan_raw_x;
static int g_aim_orphan_raw_y;
/* A config switch asked for the anchor reset while the old virtual finger was
 * still down (orphan release pending); apply it once the orphan is lifted. */
static bool g_aim_anchor_reset_pending;

static int aim_abs_int(int value)
{
    return value < 0 ? -value : value;
}

/* Sleep interval and raw-coordinate jitter must not be predictable from the
 * config alone: use a per-boot seeded xorshift instead of fixed offsets. */
static u32 aim_rand_u32(void)
{
    u32 x = g_aim_rng_state;

    if (!x)
        x = 0x9e3779b9U;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    if (!x)
        x = 0x85ebca6bU;
    g_aim_rng_state = x;
    return x;
}

/* Signed offset in [-limit, limit] raw units; at least 1, capped at 8 even
 * for high-resolution panels (a 4096-wide panel gives limit 1). */
static int aim_raw_jitter(int span)
{
    int limit = span / 8192;
    unsigned int range;

    if (limit < 1)
        limit = 1;
    if (limit > 8)
        limit = 8;
    range = (unsigned int)(2 * limit + 1);
    return (int)(aim_rand_u32() % range) - limit;
}

static int aim_clamp_int(int value, int low, int high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return value;
}

/* 把本 tick 使用的触摸板量程填进 aim_status（AIM ABI 里这几项是 uint32）。 */
static void aim_status_set_panel_locked(int x_min, int x_max, int y_min, int y_max)
{
    g_aim_status.panel_x_min = (uint32_t)x_min;
    g_aim_status.panel_x_max = (uint32_t)x_max;
    g_aim_status.panel_y_min = (uint32_t)y_min;
    g_aim_status.panel_y_max = (uint32_t)y_max;
    g_aim_status.panel_ready = 1;
}

static void aim_status_clear_panel_locked(void)
{
    g_aim_status.panel_x_min = 0;
    g_aim_status.panel_x_max = 0;
    g_aim_status.panel_y_min = 0;
    g_aim_status.panel_y_max = 0;
    g_aim_status.panel_ready = 0;
}

/*
 * 解析本 tick 使用的触摸板量程：config 里四个 panel 字段非全 0 时以 config
 * 为准，否则读后端缓存（V1: touch.c read-proxy patch 时缓存的 absinfo；
 * V2: input_event kprobe 首次识别触屏时缓存的 absinfo）。
 * 返回 false 表示面板尚未就绪，调用方跳过本 tick 并置 last_errno=-EAGAIN。
 */
static bool aim_panel_locked(const struct aim_config_req *cfg,
                             int *x_min, int *x_max, int *y_min, int *y_max)
{
    if (cfg->panel_x_min != 0 || cfg->panel_x_max != 0 ||
        cfg->panel_y_min != 0 || cfg->panel_y_max != 0) {
        if (cfg->panel_x_max <= cfg->panel_x_min ||
            cfg->panel_y_max <= cfg->panel_y_min)
            return false;
        *x_min = cfg->panel_x_min;
        *x_max = cfg->panel_x_max;
        *y_min = cfg->panel_y_min;
        *y_max = cfg->panel_y_max;
        return true;
    }

    if (cfg->backend == AIM_BACKEND_V1) {
        if (!touch_get_panel_range(x_min, x_max, y_min, y_max))
            return false;
    } else if (cfg->backend == AIM_BACKEND_V2) {
        if (!touch_v2_panel_range(x_min, x_max, y_min, y_max))
            return false;
    } else {
        return false;
    }

    return *x_max > *x_min && *y_max > *y_min;
}

/*
 * 屏幕像素 -> 触摸屏 raw 坐标。
 *
 * 必须与 IMGUI_UE4/jni/UI/touch.cpp 的 换算注入坐标() 完全一致，只是改成
 * 1e6 定点整数运算（该函数用 0.0..1.0 的 float）：
 *   1. u = clamp(screen_x / screen_w, 0, 1)，v 同理；
 *   2. 先撤销翻转：if (flip_x) u = 1 - u；if (flip_y) v = 1 - v；
 *   3. 按 rotation 做 映射坐标() 的逆变换（映射坐标() 先旋转后翻转，这里反
 *      着来，所以 rotation 1 与 3 的 u/v 是互换的）：
 *        case 1: u' = 1 - v, v' = u
 *        case 2: u' = 1 - u, v' = 1 - v
 *        case 3: u' = v,     v' = 1 - u
 *        default: u' = u,    v' = v
 *   4. raw = panel_min + u' * (panel_max - panel_min)。
 *
 * touch.cpp 里 g_原始宽 = abs maximum + 1、min 隐含 0，因此它对 u==1 时算出的
 * 值与这里的 general 公式一致。调用前 screen_w/screen_h 必须 > 0。
 */
static void aim_screen_to_panel_locked(int panel_x_min, int panel_x_max,
                                       int panel_y_min, int panel_y_max,
                                       int screen_x, int screen_y,
                                       int *raw_x, int *raw_y)
{
    const struct aim_config_req *cfg = &g_aim_config;
    s64 u, v, out_u, out_v;
    int sx, sy;

    sx = aim_clamp_int(screen_x, 0, cfg->screen_w);
    sy = aim_clamp_int(screen_y, 0, cfg->screen_h);

    u = div_s64((s64)sx * AIM_SCALE, cfg->screen_w);
    v = div_s64((s64)sy * AIM_SCALE, cfg->screen_h);

    if (cfg->flip_x)
        u = AIM_SCALE - u;
    if (cfg->flip_y)
        v = AIM_SCALE - v;

    switch (cfg->rotation & 3U) {
    case 1:
        out_u = AIM_SCALE - v;
        out_v = u;
        break;
    case 2:
        out_u = AIM_SCALE - u;
        out_v = AIM_SCALE - v;
        break;
    case 3:
        out_u = v;
        out_v = AIM_SCALE - u;
        break;
    default:
        out_u = u;
        out_v = v;
        break;
    }

    *raw_x = panel_x_min +
             (int)div_s64(out_u * ((s64)panel_x_max - (s64)panel_x_min),
                          AIM_SCALE);
    *raw_y = panel_y_min +
             (int)div_s64(out_v * ((s64)panel_y_max - (s64)panel_y_min),
                          AIM_SCALE);
}

/*
 * 按 config.part 取出该目标的部位点。屏幕坐标无效（<=0 或超出合理上限）的
 * 目标点直接丢弃，避免用户态脏数据参与选靶。
 */
static bool aim_part_point(const struct aim_target *target, unsigned int part,
                           int *x, int *y)
{
    int px, py;

    switch (part) {
    case AIM_PART_HEAD:
        px = target->head_x;
        py = target->head_y;
        break;
    case AIM_PART_CHEST:
        px = target->chest_x;
        py = target->chest_y;
        break;
    case AIM_PART_PELVIS:
        px = target->pelvis_x;
        py = target->pelvis_y;
        break;
    default:
        return false;
    }

    if (px <= 0 || py <= 0)
        return false;
    if (px > AIM_MAX_COORD || py > AIM_MAX_COORD)
        return false;

    *x = px;
    *y = py;
    return true;
}

/* 按 backend 注入一次 down/up。进程上下文，可睡眠（touch_* 内部自己加锁）。 */
static long aim_inject_locked(unsigned int backend, int slot,
                              int raw_x, int raw_y, int down)
{
    long ret;

    if (backend == AIM_BACKEND_V1)
        return touch_inject(slot, raw_x, raw_y, down);
    if (backend != AIM_BACKEND_V2)
        return -EINVAL;

    ret = touch_v2_inject(slot, raw_x, raw_y, down);
    /* 事件池只在真实 SYN_REPORT 或 kick 时下发；没有真实触摸帧时靠 kick
     * 把池刷给触摸屏驱动，否则虚拟手指只会停在上一帧。 */
    touch_v2_kick();
    return ret;
}

/*
 * 抬起虚拟手指。注入失败时保留 finger_down 状态，让后续 tick 继续重试，
 * 避免游戏侧手指卡在按下状态；成功才清 locked/release_count。
 */
static void aim_release_locked(void)
{
    long ret;

    if (!g_aim_finger_down)
        return;

    ret = aim_inject_locked(g_aim_config.backend, g_aim_config.slot,
                            g_aim_raw_x, g_aim_raw_y, 0);
    if (ret < 0) {
        /* 抬手事件没发出去：手指实际上还按着，locked 不能再报 0，
         * 让后续 tick 继续重试。 */
        g_aim_status.last_errno = (int)ret;
        return;
    }

    g_aim_finger_down = false;
    g_aim_status.locked = 0;
    g_aim_status.release_count++;
    g_aim_status.last_errno = 0;
}

/* 本 tick 没有可用目标（或 aim 已关闭）：连续 release_frames 个 tick 后抬手。 */
static void aim_idle_locked(void)
{
    g_aim_status.target_screen_x = 0;
    g_aim_status.target_screen_y = 0;
    g_aim_status.target_dist_m = 0;

    if (!g_aim_finger_down)
        return;

    if (g_aim_idle_ticks < 0xffffffffU)
        g_aim_idle_ticks++;
    if (g_aim_idle_ticks >= g_aim_config.release_frames)
        aim_release_locked();
}

/*
 * 一个自瞄周期（持 g_aim_lock）。选靶规则：
 *   - 只考虑 dist_m <= range_m 且部位点屏幕坐标有效（>0）的目标；
 *   - 屏幕中心到部位点的距离平方最小者胜出；
 *   - fov_radius != 0 时要求该距离平方 <= fov_radius^2，0 表示不限 FOV。
 * 移动规则：误差 = 目标点 - 虚拟手指屏幕位置；两轴 |误差| 都 <= dead_zone
 * 时不动；否则单轴步长 = 误差 / smooth（非零方向至少 1 像素），再夹紧到
 * max_step_pct * screen_w(或 screen_h) / 100。
 */
static void aim_tick_locked(void)
{
    struct aim_config_req *cfg = &g_aim_config;
    const struct aim_target *best = NULL;
    int best_x = 0;
    int best_y = 0;
    int candidates = 0;
    int center_x, center_y;
    unsigned int count;
    unsigned int i;

    g_aim_status.ticks++;
    g_aim_status.abi_version = AIM_ABI_VERSION;
    g_aim_status.running = g_aim_initialized ? 1U : 0U;
    g_aim_status.enabled = cfg->enabled ? 1U : 0U;
    g_aim_status.backend = cfg->backend;

    /* 配置切换时旧槽位抬手失败留下的 tracking-id：每个 tick 重试一次。 */
    if (g_aim_orphan_pending) {
        long ret = aim_inject_locked(g_aim_orphan_backend,
                                     g_aim_orphan_slot,
                                     g_aim_orphan_raw_x,
                                     g_aim_orphan_raw_y, 0);
        if (ret >= 0) {
            /* The old finger is really lifted now: finish the state cleanup
             * that the failed release in aim_ioctl_config() could not do. */
            g_aim_orphan_pending = false;
            g_aim_status.last_errno = 0;
            if (g_aim_finger_down) {
                g_aim_finger_down = false;
                g_aim_status.locked = 0;
                g_aim_status.release_count++;
            }
            if (g_aim_anchor_reset_pending) {
                if (cfg->enabled) {
                    g_aim_finger_x = cfg->anchor_x;
                    g_aim_finger_y = cfg->anchor_y;
                }
                g_aim_anchor_reset_pending = false;
            }
        } else {
            g_aim_status.last_errno = (int)ret;
        }
    }

    if (!cfg->enabled || cfg->screen_w <= 0 || cfg->screen_h <= 0) {
        g_aim_status.target_count = 0;
        g_aim_status.locked = 0;
        if (!cfg->enabled && !g_aim_orphan_pending)
            g_aim_suspended = true;
        aim_idle_locked();
        return;
    }

    center_x = cfg->screen_w / 2;
    center_y = cfg->screen_h / 2;
    count = g_aim_targets.count;
    if (count > AIM_MAX_TARGETS)
        count = AIM_MAX_TARGETS;

    {
        s64 best_d2 = 0;

        for (i = 0; i < count; i++) {
            const struct aim_target *target = &g_aim_targets.targets[i];
            s64 dx, dy, d2;
            int px, py;

            if (target->dist_m < 0)
                continue;
            if ((uint32_t)target->dist_m > cfg->range_m)
                continue;
            if (!aim_part_point(target, cfg->part, &px, &py))
                continue;

            dx = (s64)px - center_x;
            dy = (s64)py - center_y;
            d2 = dx * dx + dy * dy;
            if (cfg->fov_radius != 0 &&
                d2 > (s64)cfg->fov_radius * (s64)cfg->fov_radius)
                continue;

            candidates++;
            if (best == NULL || d2 < best_d2) {
                best = target;
                best_x = px;
                best_y = py;
                best_d2 = d2;
            }
        }
    }

    g_aim_status.target_count = (uint32_t)candidates;

    if (best == NULL) {
        g_aim_status.locked = 0;
        aim_idle_locked();
        return;
    }

    g_aim_idle_ticks = 0;
    g_aim_status.target_screen_x = best_x;
    g_aim_status.target_screen_y = best_y;
    g_aim_status.target_dist_m = best->dist_m;

    {
        int error_x = best_x - g_aim_finger_x;
        int error_y = best_y - g_aim_finger_y;
        int dead = (int)cfg->dead_zone;
        int panel_x_min, panel_x_max, panel_y_min, panel_y_max;
        int raw_x, raw_y;
        long ret;

        /* 面板量程先于步进检查：若先推进 finger 再因面板未就绪返回，
         * 面板首次就绪那一帧的 down 会直接出现在已贴近目标的坐标上，
         * 没有从 anchor 起步的平滑过程（也可能瞬间点到游戏 UI）。 */
        if (!aim_panel_locked(cfg, &panel_x_min, &panel_x_max,
                              &panel_y_min, &panel_y_max)) {
            aim_status_clear_panel_locked();
            g_aim_status.locked = 0;
            g_aim_status.last_errno = -EAGAIN;
            return;
        }
        aim_status_set_panel_locked(panel_x_min, panel_x_max,
                                    panel_y_min, panel_y_max);

        if (aim_abs_int(error_x) > dead || aim_abs_int(error_y) > dead) {
            int smooth = (int)cfg->smooth;
            int max_step_x, max_step_y;
            int step_x, step_y;

            /* 误差 / smooth 的整数除法；方向非 0 时至少要动 1 像素。 */
            step_x = error_x / smooth;
            step_y = error_y / smooth;
            if (step_x == 0 && error_x != 0)
                step_x = error_x > 0 ? 1 : -1;
            if (step_y == 0 && error_y != 0)
                step_y = error_y > 0 ? 1 : -1;

            /* 单 tick 位移上限：屏幕宽(高)的 max_step_pct%。 */
            max_step_x = (int)((s64)cfg->max_step_pct * cfg->screen_w / 100);
            max_step_y = (int)((s64)cfg->max_step_pct * cfg->screen_h / 100);
            if (max_step_x < 1)
                max_step_x = 1;
            if (max_step_y < 1)
                max_step_y = 1;
            step_x = aim_clamp_int(step_x, -max_step_x, max_step_x);
            step_y = aim_clamp_int(step_y, -max_step_y, max_step_y);

            g_aim_finger_x = aim_clamp_int(g_aim_finger_x + step_x,
                                           0, cfg->screen_w);
            g_aim_finger_y = aim_clamp_int(g_aim_finger_y + step_y,
                                           0, cfg->screen_h);
        }

        aim_screen_to_panel_locked(panel_x_min, panel_x_max,
                                   panel_y_min, panel_y_max,
                                   g_aim_finger_x, g_aim_finger_y,
                                   &raw_x, &raw_y);

        /* V2 only: a few raw units of contact jitter so the injected finger
         * does not sit on mathematically identical coordinates every tick.
         * The smooth aim path keeps its exact screen-space position; only the
         * panel-level report is nudged, and the recorded raw coordinate is the
         * jittered one so the eventual lift releases exactly what we pressed. */
        if (cfg->backend == AIM_BACKEND_V2) {
            int jx = aim_raw_jitter(panel_x_max - panel_x_min);
            int jy = aim_raw_jitter(panel_y_max - panel_y_min);

            raw_x = aim_clamp_int(raw_x + jx, panel_x_min, panel_x_max);
            raw_y = aim_clamp_int(raw_y + jy, panel_y_min, panel_y_max);
        }

        ret = aim_inject_locked(cfg->backend, cfg->slot, raw_x, raw_y, 1);
        if (ret < 0) {
            /* 常见是 -EAGAIN：touch 后端还没被用户态 TOUCH_IOC_INIT 初始化。
             * 只记录状态，不打印，避免每个 tick 刷屏。 */
            g_aim_status.locked = 0;
            g_aim_status.last_errno = (int)ret;
            return;
        }

        /* 注入成功后才声称已锁定：注入失败时状态页不能报 locked。 */
        g_aim_status.locked = 1;
        g_aim_finger_down = true;
        g_aim_raw_x = raw_x;
        g_aim_raw_y = raw_y;
        g_aim_status.inject_x = raw_x;
        g_aim_status.inject_y = raw_y;
        g_aim_status.injected_events++;
        g_aim_status.last_errno = 0;
    }
}

/* 周期睡眠：长周期用 msleep（jiffies 粒度足够），短周期用 usleep_range。
 * S 级：实际间隔在 ±12.5% 内随机，避免固定节拍被识别。 */
static void aim_sleep_us(unsigned int interval_us)
{
    unsigned int spread = interval_us / 8U;
    unsigned int jittered;

    if (spread) {
        jittered = interval_us - spread +
                   aim_rand_u32() % (2U * spread + 1U);
        interval_us = jittered;
    }
    if (interval_us >= 20000U)
        msleep(DIV_ROUND_UP(interval_us, 1000U));
    else
        usleep_range(interval_us, interval_us + 200U);
}

static int aim_thread_fn(void *unused)
{
    while (!kthread_should_stop()) {
        unsigned int interval_us;
        bool suspended;

        mutex_lock(&g_aim_lock);
        if (g_aim_stopping) {
            mutex_unlock(&g_aim_lock);
            break;
        }
        suspended = g_aim_suspended;
        if (!suspended)
            aim_tick_locked();
        interval_us = g_aim_config.interval_us;
        mutex_unlock(&g_aim_lock);

        if (interval_us < AIM_INTERVAL_MIN_US)
            interval_us = AIM_INTERVAL_MIN_US;
        if (interval_us > AIM_INTERVAL_MAX_US)
            interval_us = AIM_INTERVAL_MAX_US;

        if (suspended)
            wait_event_interruptible(g_aim_wait,
                READ_ONCE(g_aim_stopping) ||
                !READ_ONCE(g_aim_suspended) ||
                kthread_should_stop());
        else
            aim_sleep_us(interval_us);
    }

    return 0;
}

int aim_init(void)
{
    struct task_struct *task;

    init_waitqueue_head(&g_aim_wait);

    mutex_lock(&g_aim_lock);
    if (g_aim_initialized) {
        mutex_unlock(&g_aim_lock);
        return 0;
    }

    memset(&g_aim_config, 0, sizeof(g_aim_config));
    memset(&g_aim_targets, 0, sizeof(g_aim_targets));
    memset(&g_aim_status, 0, sizeof(g_aim_status));

    g_aim_config.abi_version = AIM_ABI_VERSION;
    g_aim_config.enabled = 0;
    /* V1 只 patch uid==1000 的读取方，游戏进程 uid 不是 1000，实际不生效；
     * 默认后端必须是 V2。 */
    g_aim_config.backend = AIM_BACKEND_V2;
    g_aim_config.part = AIM_PART_CHEST;
    g_aim_config.slot = 8;
    g_aim_config.rotation = 0;
    g_aim_config.range_m = 300;
    g_aim_config.smooth = 4;
    g_aim_config.interval_us = 8000;
    g_aim_config.dead_zone = 2;
    g_aim_config.max_step_pct = 10;
    g_aim_config.release_frames = 3;

    g_aim_status.abi_version = AIM_ABI_VERSION;
    g_aim_status.running = 1;
    g_aim_status.backend = g_aim_config.backend;

    g_aim_finger_x = 0;
    g_aim_finger_y = 0;
    g_aim_finger_down = false;
    g_aim_raw_x = 0;
    g_aim_raw_y = 0;
    g_aim_rng_state = get_random_u32();
    if (!g_aim_rng_state)
        g_aim_rng_state = 0x9e3779b9U;
    g_aim_idle_ticks = 0;
    g_aim_orphan_pending = false;
    g_aim_anchor_reset_pending = false;
    g_aim_stopping = false;
    g_aim_suspended = true;
    g_aim_initialized = true;
    mutex_unlock(&g_aim_lock);

    /* aim_init 不依赖 touch/touch_v2 是否已 lazy 初始化：注入接口在未初始化
     * 时返回 -EAGAIN，tick 只把它记进 aim_status.last_errno。 */
    task = kthread_run(aim_thread_fn, NULL, AIM_THREAD_NAME);
    if (IS_ERR(task)) {
        mutex_lock(&g_aim_lock);
        g_aim_initialized = false;
        g_aim_status.running = 0;
        mutex_unlock(&g_aim_lock);
        return (int)PTR_ERR(task);
    }

    mutex_lock(&g_aim_lock);
    g_aim_task = task;
    mutex_unlock(&g_aim_lock);
    return 0;
}

/* 停止线程，并在 touch 后端销毁前（main.c 的调用顺序保证）做最后一次抬手。 */
void aim_exit(void)
{
    struct task_struct *task;

    mutex_lock(&g_aim_lock);
    g_aim_stopping = true;
    g_aim_suspended = true;
    task = g_aim_task;
    g_aim_task = NULL;
    mutex_unlock(&g_aim_lock);

    wake_up_interruptible(&g_aim_wait);
    if (task)
        kthread_stop(task);

    mutex_lock(&g_aim_lock);
    aim_release_locked();
    g_aim_orphan_pending = false;
    g_aim_anchor_reset_pending = false;
    g_aim_initialized = false;
    g_aim_status.running = 0;
    g_aim_status.locked = 0;
    memset(&g_aim_targets, 0, sizeof(g_aim_targets));
    mutex_unlock(&g_aim_lock);
}

/*
 * 最后一个驱动句柄关闭：先抬起虚拟手指，再挂起 tick。随后 main.c 里的
 * touch_v2_release_all()/touch_release_all() 会清空触摸后端，aim 线程不能
 * 再往里面注入。用户态下次打开驱动并下发 AIM_IOC_CONFIG(enabled=1) 时
 * aim 线程会被重新唤醒。
 */
void aim_on_driver_release(void)
{
    mutex_lock(&g_aim_lock);
    if (!g_aim_initialized) {
        mutex_unlock(&g_aim_lock);
        return;
    }
    aim_release_locked();
    /* 紧接着 main.c 会 touch_v2_release_all() 清掉所有槽位，不用再补抬。 */
    g_aim_orphan_pending = false;
    g_aim_anchor_reset_pending = false;
    g_aim_suspended = true;
    g_aim_config.enabled = 0;
    g_aim_status.enabled = 0;
    g_aim_status.locked = 0;
    mutex_unlock(&g_aim_lock);
}

/*
 * 卸载准备：保证卸载/拆 hook 期间没有 aim 线程在注入。
 * 注意这是单向的：一旦 prepare_unload 走过，aim 线程不会自动重启，
 * 资源等 mod_exit 的 aim_exit 收尾。
 */
void aim_on_prepare_unload(void)
{
    struct task_struct *task;

    mutex_lock(&g_aim_lock);
    g_aim_stopping = true;
    g_aim_suspended = true;
    task = g_aim_task;
    g_aim_task = NULL;
    mutex_unlock(&g_aim_lock);

    wake_up_interruptible(&g_aim_wait);
    if (task)
        kthread_stop(task);

    mutex_lock(&g_aim_lock);
    aim_release_locked();
    g_aim_orphan_pending = false;
    g_aim_anchor_reset_pending = false;
    g_aim_config.enabled = 0;
    g_aim_status.running = 0;
    g_aim_status.locked = 0;
    mutex_unlock(&g_aim_lock);
}

long aim_ioctl_config(void __user *arg)
{
    struct aim_config_req req;
    struct aim_config_req old;
    bool reset_finger;

    if (!arg)
        return -EINVAL;
    if (copy_from_user(&req, arg, sizeof(req)))
        return -EFAULT;

    if (req.abi_version != AIM_ABI_VERSION)
        return -EINVAL;
    if (req.slot < 0 || req.slot > AIM_SLOT_MAX)
        return -EINVAL;
    if (req.backend != AIM_BACKEND_V1 && req.backend != AIM_BACKEND_V2)
        return -EINVAL;
    if (req.part > AIM_PART_PELVIS)
        return -EINVAL;
    if (req.enabled > 1U)
        return -EINVAL;
    if (req.rotation > 3U)
        return -EINVAL;
    if (req.interval_us < AIM_INTERVAL_MIN_US ||
        req.interval_us > AIM_INTERVAL_MAX_US)
        return -EINVAL;
    if (req.smooth < 1U || req.smooth > 100U)
        return -EINVAL;
    if (req.max_step_pct < 1U || req.max_step_pct > 50U)
        return -EINVAL;
    if (req.release_frames < 1U || req.release_frames > 1000U)
        return -EINVAL;
    if (req.enabled &&
        (req.screen_w < 1 || req.screen_h < 1 ||
         req.screen_w > AIM_MAX_COORD || req.screen_h > AIM_MAX_COORD))
        return -EINVAL;
    /* anchor 会被存成虚拟手指初始屏幕位置并参与有符号差值/步进运算，
     * 必须先限幅；enabled 时还要求落在屏幕内，否则第一帧就瞬移到屏外。 */
    if (req.anchor_x < -AIM_MAX_COORD || req.anchor_x > AIM_MAX_COORD ||
        req.anchor_y < -AIM_MAX_COORD || req.anchor_y > AIM_MAX_COORD)
        return -EINVAL;
    if (req.enabled &&
        (req.anchor_x < 0 || req.anchor_x > req.screen_w ||
         req.anchor_y < 0 || req.anchor_y > req.screen_h))
        return -EINVAL;
    if (req.panel_x_min != 0 || req.panel_x_max != 0 ||
        req.panel_y_min != 0 || req.panel_y_max != 0) {
        if (req.panel_x_min < 0 || req.panel_y_min < 0)
            return -EINVAL;
        if (req.panel_x_max <= req.panel_x_min ||
            req.panel_y_max <= req.panel_y_min)
            return -EINVAL;
        /* 面板量程会参与 1e6 定点换算再强转 int；跨度接近 2^32 时结果
         * 截断成任意值，注入坐标完全错位。 */
        /* min 已要求 >=0，这里再把 max 的绝对上限也卡住：只靠跨度上限时，
         * panel_min=2147400000/panel_max=2147500000 仍能通过，定点换算后的
         * 绝对值会超过 INT_MAX 在有符号溢出。 */
        if (req.panel_x_max > AIM_MAX_COORD || req.panel_y_max > AIM_MAX_COORD)
            return -EINVAL;
        if ((s64)req.panel_x_max - (s64)req.panel_x_min > AIM_MAX_COORD ||
            (s64)req.panel_y_max - (s64)req.panel_y_min > AIM_MAX_COORD)
            return -EINVAL;
    }
    if (req.dead_zone > (uint32_t)AIM_MAX_COORD)
        return -EINVAL;
    if (req.fov_radius > (uint32_t)AIM_MAX_COORD)
        return -EINVAL;
    if (req.range_m > AIM_MAX_COORD)
        return -EINVAL;

    mutex_lock(&g_aim_lock);
    if (!g_aim_initialized) {
        mutex_unlock(&g_aim_lock);
        return -ENODEV;
    }

    old = g_aim_config;
    reset_finger = !req.enabled || !old.enabled ||
                   old.anchor_x != req.anchor_x ||
                   old.anchor_y != req.anchor_y ||
                   old.backend != req.backend ||
                   old.slot != req.slot ||
                   /* 坐标系变化也要把虚拟手指重置回新 anchor：180° 旋转
                    * （0<->2）时 anchor 数值不变，不重置的话虚拟手指会
                    * 沿用旧坐标系，首帧按到对称点上再被拉回。 */
                   old.screen_w != req.screen_w ||
                   old.screen_h != req.screen_h ||
                   old.rotation != req.rotation ||
                   old.flip_x != req.flip_x ||
                   old.flip_y != req.flip_y;
    /* 换后端/换槽位/重摆 anchor/关闭时先用旧配置抬手，避免手指卡在旧槽位。
     * 抬手失败时旧 tracking-id 还按在屏幕上：记下旧槽位/后端/坐标，交给
     * aim_tick_locked() 在后续 tick 补发。 */
    if (g_aim_finger_down && reset_finger && !g_aim_orphan_pending) {
        g_aim_orphan_backend = old.backend;
        g_aim_orphan_slot = old.slot;
        g_aim_orphan_raw_x = g_aim_raw_x;
        g_aim_orphan_raw_y = g_aim_raw_y;
        aim_release_locked();
        g_aim_orphan_pending = g_aim_finger_down;
    }
    /* If an older slot is still waiting for its orphan release, its saved
     * backend/slot/coordinates stay untouched: overwriting them with the
     * current config would strand the finger that is really still down. */

    g_aim_config = req;
    g_aim_idle_ticks = 0;

    if (reset_finger && !g_aim_finger_down) {
        g_aim_finger_x = req.anchor_x;
        g_aim_finger_y = req.anchor_y;
        g_aim_anchor_reset_pending = false;
    } else if (reset_finger && g_aim_orphan_pending) {
        g_aim_anchor_reset_pending = true;
    }

    g_aim_status.enabled = req.enabled ? 1U : 0U;
    g_aim_status.backend = req.backend;
    g_aim_status.abi_version = AIM_ABI_VERSION;

    /* 关闭自瞄但还有旧槽位 pending 抬手时保持线程运行，好让它把抬起补完。 */
    g_aim_suspended = req.enabled == 0 && !g_aim_orphan_pending;
    if (req.enabled || g_aim_orphan_pending)
        wake_up_interruptible(&g_aim_wait);
    mutex_unlock(&g_aim_lock);
    return 0;
}

long aim_ioctl_targets(void __user *arg)
{
    struct aim_targets_req req;

    if (!arg)
        return -EINVAL;
    if (copy_from_user(&req, arg, sizeof(req)))
        return -EFAULT;

    if (req.abi_version != AIM_ABI_VERSION)
        return -EINVAL;
    if (req.count > AIM_MAX_TARGETS)
        return -EINVAL;

    mutex_lock(&g_aim_lock);
    if (!g_aim_initialized) {
        mutex_unlock(&g_aim_lock);
        return -ENODEV;
    }
    /* seq 只供用户态判断丢帧/乱序，内核按最新一帧整体覆盖，不做排序。 */
    g_aim_targets = req;
    mutex_unlock(&g_aim_lock);
    return 0;
}

long aim_ioctl_status(void __user *arg)
{
    struct aim_status snapshot;

    if (!arg)
        return -EINVAL;

    mutex_lock(&g_aim_lock);
    snapshot = g_aim_status;
    snapshot.abi_version = AIM_ABI_VERSION;
    snapshot.running = (g_aim_initialized && !g_aim_stopping) ? 1U : 0U;
    snapshot.enabled = g_aim_config.enabled ? 1U : 0U;
    snapshot.backend = g_aim_config.backend;
    mutex_unlock(&g_aim_lock);

    if (copy_to_user(arg, &snapshot, sizeof(snapshot)))
        return -EFAULT;
    return 0;
}
