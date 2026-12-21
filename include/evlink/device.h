#ifndef EVLINK_DEVICE_H
#define EVLINK_DEVICE_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *id;
    char *name;
    char *platform;
    int battery_percent;
    bool connected;
    bool is_mock;
} EvDevice;

void ev_device_clear(EvDevice *device);
void ev_device_array_free(EvDevice *devices, size_t count);

#endif
