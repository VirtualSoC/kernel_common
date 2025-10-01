/**
 * vSoC device driver interops
 */
#ifndef _LINUX_TELEPORT_EXPRESS_DEVICE_H
#define _LINUX_TELEPORT_EXPRESS_DEVICE_H

#include <linux/types.h>

void handle_touchscreen_hotplug(int id);
void handle_keyboard_hotplug(int id);
void handle_display_hotplug(u64 display_id);

void display_hotplug_notify(int id);


#endif /* _LINUX_TELEPORT_EXPRESS_DEVICE_H */
