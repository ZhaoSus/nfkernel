#ifndef DFM_INPUT_H
#define DFM_INPUT_H

/*
 * 内核输入模块：在 input_event() 上挂 kprobe，捕获触摸屏手指与音量键事件，
 * 由用户态通过 KINPUT_IOC_STATE 轮询，代替 open("/dev/input/eventN") 读屏。
 * 只读输入事件流，不写游戏内存。
 */

long kinput_init(void);
void kinput_exit(void);
long kinput_state_ioctl(void __user *arg);

#endif /* DFM_INPUT_H */
