#ifndef TOUCH_H
#define TOUCH_H

#include <linux/uaccess.h>

long touch_init(void);
long touch_event(void __user *arg);
long touch_get_status(void __user *arg);
long touch_inject(int slot, int x, int y, int down);
bool touch_get_panel_range(int *xmin, int *xmax, int *ymin, int *ymax);
void touch_release_all(void);
int touch_quiesce_read_hook(void);
void touch_abort_unload(void);
void touch_exit(void);

#endif /* TOUCH_H */
