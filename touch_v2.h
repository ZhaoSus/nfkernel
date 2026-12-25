#ifndef TOUCH_V2_H
#define TOUCH_V2_H

#include <linux/uaccess.h>

long touch_v2_init(void);
long touch_v2_event(void __user *arg);
void touch_v2_release_all(void);
bool touch_v2_has_pending_events(void);

/* aim.c kernel-thread injection/delivery entry points (process context). */
long touch_v2_inject(int slot, int x, int y, int down);
void touch_v2_kick(void);
bool touch_v2_panel_range(int *xmin, int *xmax, int *ymin, int *ymax);
void touch_v2_exit(void);

/* True only on the CPU currently replaying synthetic events through
 * input_event(); input.c uses this to keep injected fingers out of its
 * real-touch snapshot without relying on tracking-id ranges. */
bool touch_v2_is_injecting(void);

#endif /* TOUCH_V2_H */
