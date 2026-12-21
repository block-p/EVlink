#include "evlink/device.h"

#include <glib.h>

void ev_device_clear(EvDevice *device) {
    if (device == NULL) return;
    g_free(device->id);
    g_free(device->name);
    g_free(device->platform);
    *device = (EvDevice){0};
}

void ev_device_array_free(EvDevice *devices, size_t count) {
    if (devices == NULL) return;
    for (size_t index = 0; index < count; index++) ev_device_clear(&devices[index]);
    g_free(devices);
}
