#ifndef DFM_AIM_H
#define DFM_AIM_H

#ifdef __KERNEL__
#include <linux/compiler.h>
#include <linux/types.h>
#endif

/*
 * 内核自瞄（AIM V1/V2）。
 *
 * 用户态通过 AIM_IOC_CONFIG / AIM_IOC_TARGETS 下发屏幕参数和每帧候选目标，
 * AIM_IOC_STATUS 读取运行状态。内核侧 dfm_aim kthread 周期选目标，用整数
 * 数学更新虚拟手指屏幕坐标，再经 touch.c（V1 read-proxy）或 touch_v2.c
 * （V2 input_event 事件池）注入触摸屏。全程只读游戏视角数据，不写游戏内存。
 */

int aim_init(void);
void aim_exit(void);

long aim_ioctl_config(void __user *arg);
long aim_ioctl_targets(void __user *arg);
long aim_ioctl_status(void __user *arg);

/* 驱动生命周期钩子：main.c 在 drv_release / prepare_unload 里调用。 */
void aim_on_driver_release(void);
void aim_on_prepare_unload(void);

#endif /* DFM_AIM_H */
