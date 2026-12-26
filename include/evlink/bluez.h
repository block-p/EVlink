#ifndef EVLINK_BLUEZ_H
#define EVLINK_BLUEZ_H

#include <gio/gio.h>

typedef struct {
    GDBusConnection *system_bus;
    GCancellable *cancellable; /* borrowed for the lifetime of a worker */
    GMutex pairing_lock;
    gboolean pairing_lock_initialized;
} EvBluez;

typedef gboolean (*EvBluezPairConfirmationFunc)(const char *device_path, guint32 passkey,
                                                gpointer user_data, GError **error);

gboolean ev_bluez_open(EvBluez *bluez, GError **error);
void ev_bluez_close(EvBluez *bluez);
GVariant *ev_bluez_list_adapters(EvBluez *bluez, GError **error);
GVariant *ev_bluez_list_nearby_devices(EvBluez *bluez, GError **error);
gboolean ev_bluez_set_powered(EvBluez *bluez, const char *adapter_path, gboolean powered, GError **error);
gboolean ev_bluez_set_discovery(EvBluez *bluez, const char *adapter_path, gboolean enabled, GError **error);
gboolean ev_bluez_set_connected(EvBluez *bluez, const char *device_path, gboolean connected, GError **error);
const char *ev_bluez_detect_platform(EvBluez *bluez, const char *path);
gboolean ev_bluez_pair(EvBluez *bluez, const char *device_path, const char *platform,
                       char **name_out, GError **error);
gboolean ev_bluez_pair_with_confirmation(EvBluez *bluez, const char *device_path,
                                         const char *platform, char **name_out,
                                         EvBluezPairConfirmationFunc confirm,
                                         gpointer user_data, GError **error);
void ev_bluez_refresh_devices(EvBluez *bluez, GPtrArray *devices);
gboolean ev_bluez_get_device_status(EvBluez *bluez, const char *device_path,
                                    gboolean *connected, int *battery_percent, GError **error);
char *ev_bluez_resolve_device_path(EvBluez *bluez, const char *device_path);

/* Adapter presentation: EVlink sets a BlueZ adapter Alias to "MacBook Pro" so
 * phones discover this computer as a Mac. The writable alias also updates the
 * controller local name; changing the Bluetooth Class still needs the root
 * btmgmt helper documented by `evlinkctl identity`. */
GVariant *ev_bluez_list_adapter_identities(EvBluez *bluez, GError **error);
gboolean ev_bluez_prepare_macbook_identity(EvBluez *bluez, GError **error);

#endif
