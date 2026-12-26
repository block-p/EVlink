#include "evlink/bluez.h"
#include "evlink/device.h"

#include <fcntl.h>
#include <linux/rfkill.h>
#include <string.h>
#include <unistd.h>

#define BLUEZ_NAME "org.bluez"
#define BLUEZ_ROOT "/"
#define BLUEZ_OBJECT_MANAGER "org.freedesktop.DBus.ObjectManager"
#define BLUEZ_ADAPTER "org.bluez.Adapter1"
#define BLUEZ_DEVICE "org.bluez.Device1"
#define BLUEZ_AGENT_MANAGER "org.bluez.AgentManager1"
#define BLUEZ_AGENT "org.bluez.Agent1"
#define DBUS_PROPERTIES "org.freedesktop.DBus.Properties"
#define BLUEZ_AGENT_MANAGER_PATH "/org/bluez"

typedef struct {
    GDBusConnection *bus;
    char *device_path;
    EvBluezPairConfirmationFunc confirm;
    gpointer user_data;
    GMutex mutex;
    GCond cond;
    guint pending;
    gboolean confirmation_denied;
} PairAgent;

typedef struct {
    PairAgent *agent;
    GDBusMethodInvocation *invocation;
    guint32 passkey;
} PairConfirmRequest;

static const char agent_xml[] =
    "<node><interface name='org.bluez.Agent1'>"
    "<method name='Release'/>"
    "<method name='RequestPinCode'><arg type='o' direction='in'/><arg type='s' direction='out'/></method>"
    "<method name='DisplayPinCode'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='RequestPasskey'><arg type='o' direction='in'/><arg type='u' direction='out'/></method>"
    "<method name='DisplayPasskey'><arg type='o' direction='in'/><arg type='u' direction='in'/><arg type='q' direction='in'/></method>"
    "<method name='RequestConfirmation'><arg type='o' direction='in'/><arg type='u' direction='in'/></method>"
    "<method name='RequestAuthorization'><arg type='o' direction='in'/></method>"
    "<method name='AuthorizeService'><arg type='o' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='Cancel'/></interface></node>";

static const GDBusInterfaceVTable agent_vtable;

static GQuark bluez_error_quark(void) {
    return g_quark_from_static_string("evlink-bluez-error");
}

static gboolean is_remote_error(const GError *error, const char *suffix) {
    if (error == NULL) return FALSE;
    char *remote = g_dbus_error_get_remote_error(error);
    gboolean matches = remote != NULL && g_str_has_suffix(remote, suffix);
    g_free(remote);
    return matches;
}

static void agent_method_call(GDBusConnection *connection, const char *sender,
                              const char *object_path, const char *interface_name,
                              const char *method_name, GVariant *parameters,
                              GDBusMethodInvocation *invocation, gpointer user_data);

static const GDBusInterfaceVTable agent_vtable = {
    .method_call = agent_method_call
};

static gboolean is_auth_rejection(const GError *error) {
    if (error == NULL) return FALSE;
    char *remote = g_dbus_error_get_remote_error(error);
    gboolean rejected = remote != NULL &&
        (g_str_has_suffix(remote, "AuthenticationCanceled") ||
         g_str_has_suffix(remote, "AuthenticationFailed") ||
         g_str_has_suffix(remote, "AuthenticationRejected") ||
         g_str_has_suffix(remote, "Canceled") ||
         g_str_has_suffix(remote, "Rejected"));
    g_free(remote);
    return rejected;
}

static gpointer confirm_request_thread(gpointer user_data) {
    PairConfirmRequest *request = user_data;
    GError *error = NULL;
    gboolean accepted = request->agent->confirm != NULL &&
        request->agent->confirm(request->agent->device_path, request->passkey,
                                request->agent->user_data, &error);
    if (!accepted) {
        g_mutex_lock(&request->agent->mutex);
        request->agent->confirmation_denied = TRUE;
        g_mutex_unlock(&request->agent->mutex);
    }
    if (accepted) g_dbus_method_invocation_return_value(request->invocation, NULL);
    else {
        const char *name = error != NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)
            ? "org.bluez.Error.Canceled" : "org.bluez.Error.Rejected";
        g_dbus_method_invocation_return_dbus_error(request->invocation, name,
            error != NULL ? error->message : "Passkey comparison was not approved");
    }
    g_clear_error(&error);
    g_object_unref(request->invocation);
    g_mutex_lock(&request->agent->mutex);
    request->agent->pending--;
    g_cond_broadcast(&request->agent->cond);
    g_mutex_unlock(&request->agent->mutex);
    g_free(request);
    return NULL;
}

static void agent_method_call(GDBusConnection *connection, const char *sender,
                              const char *object_path, const char *interface_name,
                              const char *method_name, GVariant *parameters,
                              GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    PairAgent *agent = user_data;
    if (g_str_equal(method_name, "Release") || g_str_equal(method_name, "Cancel")) {
        g_dbus_method_invocation_return_value(invocation, NULL);
        return;
    }
    const char *device_path = NULL;
    if (g_str_equal(method_name, "AuthorizeService")) {
        const char *uuid = NULL;
        g_variant_get(parameters, "(&o&s)", &device_path, &uuid);
        (void)uuid;
    } else if (g_str_equal(method_name, "DisplayPinCode")) {
        const char *pin = NULL;
        g_variant_get(parameters, "(&o&s)", &device_path, &pin);
        (void)pin;
    } else if (g_str_equal(method_name, "DisplayPasskey")) {
        guint32 passkey = 0;
        guint16 entered = 0;
        g_variant_get(parameters, "(&ouq)", &device_path, &passkey, &entered);
        (void)passkey; (void)entered;
    } else if (g_str_equal(method_name, "RequestAuthorization")) {
        g_variant_get(parameters, "(&o)", &device_path);
    } else if (g_str_equal(method_name, "RequestConfirmation")) {
        guint32 passkey = 0;
        g_variant_get(parameters, "(&ou)", &device_path, &passkey);
        if (!g_str_equal(device_path, agent->device_path) || agent->confirm == NULL) {
            g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.Rejected",
                "EVlink requires an explicit passkey comparison for the selected phone");
            return;
        }
        PairConfirmRequest *request = g_new0(PairConfirmRequest, 1);
        request->agent = agent;
        request->invocation = g_object_ref(invocation);
        request->passkey = passkey;
        g_mutex_lock(&agent->mutex);
        agent->pending++;
        g_mutex_unlock(&agent->mutex);
        GThread *thread = g_thread_new("evlink-passkey-confirm", confirm_request_thread, request);
        g_thread_unref(thread);
        return;
    } else if (g_str_equal(method_name, "RequestPinCode") || g_str_equal(method_name, "RequestPasskey")) {
        g_variant_get(parameters, "(&o)", &device_path);
        g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.Rejected",
            "Passkey entry is not enabled for this EVlink pairing flow");
        return;
    } else {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
            "This Bluetooth agent request is not supported");
        return;
    }
    if (!g_str_equal(device_path, agent->device_path)) {
        g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.Rejected",
            "This temporary agent is scoped to the phone selected in EVlink");
        return;
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static char *register_pair_agent(EvBluez *bluez, const char *device_path,
                                 EvBluezPairConfirmationFunc confirm, gpointer user_data,
                                 PairAgent **agent_out, guint *registration_out, GError **error) {
    static gint next_id = 1;
    GError *local = NULL;
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(agent_xml, &local);
    if (node == NULL) {
        g_propagate_error(error, local);
        return NULL;
    }
    gint id = g_atomic_int_add(&next_id, 1);
    char *path = g_strdup_printf("/org/evlink/agent/pair%d", id);
    PairAgent *agent = g_new0(PairAgent, 1);
    agent->bus = bluez->system_bus;
    agent->device_path = g_strdup(device_path);
    agent->confirm = confirm;
    agent->user_data = user_data;
    g_mutex_init(&agent->mutex);
    g_cond_init(&agent->cond);
    guint registration = g_dbus_connection_register_object(bluez->system_bus, path,
        node->interfaces[0], &agent_vtable, agent, NULL, &local);
    g_dbus_node_info_unref(node);
    if (registration == 0) {
        g_propagate_error(error, local);
        g_cond_clear(&agent->cond);
        g_mutex_clear(&agent->mutex);
        g_free(agent->device_path);
        g_free(agent);
        g_free(path);
        return NULL;
    }
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME,
        BLUEZ_AGENT_MANAGER_PATH, BLUEZ_AGENT_MANAGER, "RegisterAgent",
        g_variant_new("(os)", path, "DisplayYesNo"), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &local);
    if (reply == NULL) goto fail;
    g_variant_unref(reply);
    reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME,
        BLUEZ_AGENT_MANAGER_PATH, BLUEZ_AGENT_MANAGER, "RequestDefaultAgent",
        g_variant_new("(o)", path), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, &local);
    if (reply == NULL) {
        GError *ignored = NULL;
        GVariant *unregistered = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME,
            BLUEZ_AGENT_MANAGER_PATH, BLUEZ_AGENT_MANAGER, "UnregisterAgent",
            g_variant_new("(o)", path), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &ignored);
        g_clear_pointer(&unregistered, g_variant_unref);
        g_clear_error(&ignored);
        goto fail;
    }
    g_variant_unref(reply);
    *agent_out = agent;
    *registration_out = registration;
    return path;
fail:
    g_dbus_connection_unregister_object(bluez->system_bus, registration);
    g_cond_clear(&agent->cond);
    g_mutex_clear(&agent->mutex);
    g_free(agent->device_path);
    g_free(agent);
    g_free(path);
    g_propagate_error(error, local);
    return NULL;
}

static void unregister_pair_agent(EvBluez *bluez, const char *path, PairAgent *agent,
                                  guint registration) {
    GError *ignored = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME,
        BLUEZ_AGENT_MANAGER_PATH, BLUEZ_AGENT_MANAGER, "UnregisterAgent",
        g_variant_new("(o)", path), G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 3000, NULL, &ignored);
    g_clear_pointer(&reply, g_variant_unref);
    g_clear_error(&ignored);
    g_dbus_connection_unregister_object(bluez->system_bus, registration);
    g_mutex_lock(&agent->mutex);
    while (agent->pending > 0) g_cond_wait(&agent->cond, &agent->mutex);
    g_mutex_unlock(&agent->mutex);
    g_cond_clear(&agent->cond);
    g_mutex_clear(&agent->mutex);
    g_free(agent->device_path);
    g_free(agent);
    g_free((char *)path);
}

gboolean ev_bluez_open(EvBluez *bluez, GError **error) {
    g_return_val_if_fail(bluez != NULL, FALSE);
    if (!bluez->pairing_lock_initialized) {
        g_mutex_init(&bluez->pairing_lock);
        bluez->pairing_lock_initialized = TRUE;
    }
    bluez->system_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, error);
    return bluez->system_bus != NULL;
}

void ev_bluez_close(EvBluez *bluez) {
    if (bluez == NULL) return;
    g_clear_object(&bluez->system_bus);
    if (bluez->pairing_lock_initialized) {
        g_mutex_clear(&bluez->pairing_lock);
        bluez->pairing_lock_initialized = FALSE;
    }
}

static GVariant *get_managed_objects(EvBluez *bluez, GError **error) {
    if (bluez == NULL || bluez->system_bus == NULL) {
        g_set_error_literal(error, bluez_error_quark(), 1, "The system D-Bus connection is unavailable");
        return NULL;
    }
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, BLUEZ_ROOT,
        BLUEZ_OBJECT_MANAGER, "GetManagedObjects", NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, bluez->cancellable, error);
    if (reply == NULL) return NULL;
    GVariant *objects = NULL;
    g_variant_get(reply, "(@a{oa{sa{sv}}})", &objects);
    g_variant_unref(reply);
    return objects;
}

static GVariant *get_interfaces(GVariant *interfaces, const char *name) {
    return g_variant_lookup_value(interfaces, name, G_VARIANT_TYPE("a{sv}"));
}

static const char *get_alias(GVariant *properties) {
    const char *value = NULL;
    if (!g_variant_lookup(properties, "Alias", "&s", &value)) {
        (void)g_variant_lookup(properties, "Name", "&s", &value);
    }
    return value != NULL ? value : "Unknown device";
}

GVariant *ev_bluez_list_adapters(EvBluez *bluez, GError **error) {
    GVariant *objects = get_managed_objects(bluez, error);
    if (objects == NULL) return NULL;
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(osbb)"));
    GVariantIter iterator;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    g_variant_iter_init(&iterator, objects);
    while (g_variant_iter_next(&iterator, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *properties = get_interfaces(interfaces, BLUEZ_ADAPTER);
        if (properties != NULL) {
            const char *alias = NULL;
            gboolean powered = FALSE;
            gboolean discovering = FALSE;
            if (!g_variant_lookup(properties, "Alias", "&s", &alias)) alias = "Bluetooth adapter";
            (void)g_variant_lookup(properties, "Powered", "b", &powered);
            (void)g_variant_lookup(properties, "Discovering", "b", &discovering);
            g_variant_builder_add(&builder, "(osbb)", path, alias, powered, discovering);
            g_variant_unref(properties);
        }
        g_variant_unref(interfaces);
    }
    g_variant_unref(objects);
    return g_variant_builder_end(&builder);
}

GVariant *ev_bluez_list_nearby_devices(EvBluez *bluez, GError **error) {
    GVariant *objects = get_managed_objects(bluez, error);
    if (objects == NULL) return NULL;
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(osbb)"));
    GVariantIter iterator;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    g_variant_iter_init(&iterator, objects);
    while (g_variant_iter_next(&iterator, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *properties = get_interfaces(interfaces, BLUEZ_DEVICE);
        if (properties != NULL) {
            gboolean paired = FALSE;
            gboolean connected = FALSE;
            (void)g_variant_lookup(properties, "Paired", "b", &paired);
            (void)g_variant_lookup(properties, "Connected", "b", &connected);
            g_variant_builder_add(&builder, "(osbb)", path, get_alias(properties), paired, connected);
            g_variant_unref(properties);
        }
        g_variant_unref(interfaces);
    }
    g_variant_unref(objects);
    return g_variant_builder_end(&builder);
}

static gboolean set_property(EvBluez *bluez, const char *path, const char *interface,
                             const char *property, GVariant *value, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, path, DBUS_PROPERTIES,
        "Set", g_variant_new("(ssv)", interface, property, value), G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, error);
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static gboolean rfkill_unblock_bluetooth(void) {
    int fd = open("/dev/rfkill", O_WRONLY);
    if (fd < 0) return FALSE;
    struct rfkill_event ev = {
        .type = RFKILL_TYPE_BLUETOOTH,
        .op = RFKILL_OP_CHANGE_ALL,
        .soft = 0
    };
    ssize_t n = write(fd, &ev, sizeof ev);
    close(fd);
    return n == (ssize_t)sizeof ev;
}

gboolean ev_bluez_set_powered(EvBluez *bluez, const char *adapter_path, gboolean powered, GError **error) {
    g_return_val_if_fail(g_variant_is_object_path(adapter_path), FALSE);
    GError *first_error = NULL;
    if (set_property(bluez, adapter_path, BLUEZ_ADAPTER, "Powered", g_variant_new_boolean(powered), &first_error))
        return TRUE;
    if (powered && rfkill_unblock_bluetooth()) {
        g_usleep(100000);
        g_clear_error(&first_error);
        return set_property(bluez, adapter_path, BLUEZ_ADAPTER, "Powered", g_variant_new_boolean(TRUE), error);
    }
    g_propagate_error(error, first_error);
    return FALSE;
}

static gboolean discovery_already_in_requested_state(const GError *error, gboolean enabled) {
    if (enabled)
        return is_remote_error(error, "InProgress") || is_remote_error(error, "AlreadyExists");
    if (!is_remote_error(error, "Failed") || error->message == NULL) return FALSE;
    char *message = g_ascii_strdown(error->message, -1);
    gboolean already_stopped = strstr(message, "no discovery started") != NULL;
    g_free(message);
    return already_stopped;
}

gboolean ev_bluez_set_discovery(EvBluez *bluez, const char *adapter_path, gboolean enabled, GError **error) {
    g_return_val_if_fail(g_variant_is_object_path(adapter_path), FALSE);
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, adapter_path, BLUEZ_ADAPTER,
        enabled ? "StartDiscovery" : "StopDiscovery", NULL, G_VARIANT_TYPE("()"),
        G_DBUS_CALL_FLAGS_NONE, 10000, NULL, error);
    if (reply == NULL) {
        if (error != NULL && *error != NULL && discovery_already_in_requested_state(*error, enabled)) {
            g_clear_error(error);
            return TRUE;
        }
        return FALSE;
    }
    g_variant_unref(reply);
    return TRUE;
}

static gboolean get_device_paired(EvBluez *bluez, const char *device_path,
                                  gboolean *paired, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, device_path,
        DBUS_PROPERTIES, "Get", g_variant_new("(ss)", BLUEZ_DEVICE, "Paired"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (reply == NULL) return FALSE;
    GVariant *value = NULL;
    g_variant_get(reply, "(v)", &value);
    if (!g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN)) {
        g_variant_unref(value);
        g_variant_unref(reply);
        g_set_error_literal(error, bluez_error_quark(), 3, "BlueZ returned a malformed Paired property");
        return FALSE;
    }
    *paired = g_variant_get_boolean(value);
    g_variant_unref(value);
    g_variant_unref(reply);
    return TRUE;
}

static gboolean pair_direct(EvBluez *bluez, const char *device_path, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, device_path, BLUEZ_DEVICE,
        "Pair", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 60000, NULL, error);
    if (reply == NULL) {
        GError *cause = error != NULL ? *error : NULL;
        char *remote = cause != NULL ? g_dbus_error_get_remote_error(cause) : NULL;
        gboolean already_paired = remote != NULL && g_str_equal(remote, "org.bluez.Error.AlreadyExists");
        g_free(remote);
        if (!already_paired) return FALSE;
        if (error != NULL) g_clear_error(error);
    } else g_variant_unref(reply);
    return TRUE;
}

static char *address_from_device_path(const char *device_path) {
    const char *leaf = strrchr(device_path, '/');
    if (leaf == NULL || !g_str_has_prefix(leaf + 1, "dev_")) return NULL;
    const char *encoded = leaf + strlen("/dev_");
    if (strlen(encoded) != 17U) return NULL;
    char *address = g_strdup(encoded);
    for (gsize i = 0; i < 17U; i++) {
        if (i % 3U == 2U) {
            if (address[i] != '_') { g_free(address); return NULL; }
            address[i] = ':';
        } else if (!g_ascii_isxdigit(address[i])) { g_free(address); return NULL; }
    }
    return g_ascii_strup(address, -1);
}

static char *find_device_path_in_objects(GVariant *objects, const char *selected_path) {
    if (objects == NULL || selected_path == NULL) return NULL;
    GVariant *exact = g_variant_lookup_value(objects, selected_path, G_VARIANT_TYPE("a{sa{sv}}"));
    if (exact != NULL) {
        GVariant *dev = get_interfaces(exact, BLUEZ_DEVICE);
        g_variant_unref(exact);
        if (dev != NULL) {
            g_variant_unref(dev);
            return g_strdup(selected_path);
        }
    }
    const char *last_slash = strrchr(selected_path, '/');
    if (last_slash == NULL) return NULL;
    g_autofree char *adapter = g_strndup(selected_path, (gsize)(last_slash - selected_path));
    g_autofree char *address = address_from_device_path(selected_path);
    if (address == NULL) return NULL;
    GVariantIter iter;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    char *fallback = NULL;
    g_variant_iter_init(&iter, objects);
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *device = get_interfaces(interfaces, BLUEZ_DEVICE);
        if (device != NULL) {
            const char *candidate_address = NULL;
            const char *candidate_adapter = NULL;
            if (g_variant_lookup(device, "Address", "&s", &candidate_address) &&
                g_ascii_strcasecmp(candidate_address, address) == 0) {
                if (g_variant_lookup(device, "Adapter", "&o", &candidate_adapter) &&
                    g_str_equal(candidate_adapter, adapter)) {
                    g_free(fallback);
                    fallback = g_strdup(path);
                    g_variant_unref(device);
                    g_variant_unref(interfaces);
                    break;
                }
                if (fallback == NULL) fallback = g_strdup(path);
            }
            g_variant_unref(device);
        }
        g_variant_unref(interfaces);
    }
    return fallback;
}

static char *rediscover_selected_device(EvBluez *bluez, const char *selected_path) {
    GError *ignored = NULL;
    GVariant *objects = get_managed_objects(bluez, &ignored);
    g_clear_error(&ignored);
    if (objects == NULL) return NULL;
    char *result = find_device_path_in_objects(objects, selected_path);
    g_variant_unref(objects);
    return result;
}

char *ev_bluez_resolve_device_path(EvBluez *bluez, const char *device_path) {
    if (device_path == NULL) return NULL;
    if (bluez == NULL || bluez->system_bus == NULL || !g_variant_is_object_path(device_path))
        return g_strdup(device_path);
    char *resolved = rediscover_selected_device(bluez, device_path);
    return resolved != NULL ? resolved : g_strdup(device_path);
}

static gboolean is_missing_object_error(const GError *error) {
    return is_remote_error(error, "UnknownObject") || is_remote_error(error, "UnknownMethod");
}

static gboolean connect_first_iphone(EvBluez *bluez, const char *device_path,
                                     GError **connect_error) {
    const char *target = device_path;
    g_autofree char *rediscovered = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, device_path, BLUEZ_DEVICE,
        "Connect", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 90000, NULL, connect_error);
    if (reply == NULL && is_missing_object_error(connect_error != NULL ? *connect_error : NULL)) {
        rediscovered = rediscover_selected_device(bluez, device_path);
        if (rediscovered != NULL) {
            if (connect_error != NULL) g_clear_error(connect_error);
            target = rediscovered;
            reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, target, BLUEZ_DEVICE,
                "Connect", NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, 90000, NULL, connect_error);
        }
    }
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    gboolean paired = FALSE;
    return get_device_paired(bluez, target, &paired, connect_error) && paired;
}

gboolean ev_bluez_set_connected(EvBluez *bluez, const char *device_path, gboolean connected, GError **error) {
    g_return_val_if_fail(bluez != NULL && bluez->system_bus != NULL, FALSE);
    if (!g_variant_is_object_path(device_path)) {
        g_set_error_literal(error, bluez_error_quark(), 2, "Bluetooth device path is invalid");
        return FALSE;
    }
    const char *method = connected ? "Connect" : "Disconnect";
    GVariant *reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, device_path, BLUEZ_DEVICE,
        method, NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, connected ? 30000 : 10000, bluez->cancellable, error);
    if (reply == NULL && is_missing_object_error(error != NULL ? *error : NULL)) {
        g_autofree char *rediscovered = rediscover_selected_device(bluez, device_path);
        if (rediscovered != NULL && !g_str_equal(rediscovered, device_path)) {
            if (error != NULL) g_clear_error(error);
            reply = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, rediscovered, BLUEZ_DEVICE,
                method, NULL, G_VARIANT_TYPE("()"), G_DBUS_CALL_FLAGS_NONE, connected ? 30000 : 10000, bluez->cancellable, error);
        }
    }
    if (reply == NULL) return FALSE;
    g_variant_unref(reply);
    return TRUE;
}

static gboolean pair_agent_was_denied(PairAgent *agent) {
    g_mutex_lock(&agent->mutex);
    gboolean denied = agent->confirmation_denied;
    g_mutex_unlock(&agent->mutex);
    return denied;
}

/* A phone can expose additional services only after bonding. */
const char *ev_bluez_detect_platform(EvBluez *bluez, const char *path) {
    g_autoptr(GVariant) result = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME,
        path, DBUS_PROPERTIES, "GetAll", g_variant_new("(s)", BLUEZ_DEVICE),
        G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 4000, NULL, NULL);
    if (!result) return NULL;
    g_autoptr(GVariant) props = g_variant_get_child_value(result, 0);
    const char *modalias = NULL;
    if (g_variant_lookup(props, "Modalias", "&s", &modalias) &&
        (!g_ascii_strncasecmp(modalias,"bluetooth:v004c",15) ||
         !g_ascii_strncasecmp(modalias,"usb:v05ac",9))) return "iphone";
    g_autoptr(GVariant) manufacturer = g_variant_lookup_value(props,"ManufacturerData",G_VARIANT_TYPE("a{qv}"));
    if (manufacturer) {
        GVariantIter iter;
        guint16 company;
        g_variant_iter_init(&iter,manufacturer);
        while (g_variant_iter_next(&iter,"{qv}",&company,NULL))
            if (company == 0x004c) return "iphone";
    }
    g_autoptr(GVariant) services = g_variant_lookup_value(props,"UUIDs",G_VARIANT_TYPE("as"));
    if (services) {
        GVariantIter iter;
        const char *uuid;
        g_variant_iter_init(&iter,services);
        while (g_variant_iter_next(&iter,"&s",&uuid))
            if (!g_ascii_strcasecmp(uuid,"7905f431-b5ce-4e99-a40f-4b1e122d00d0") ||
                !g_ascii_strcasecmp(uuid,"89d3502b-0f36-433a-8ef4-c502ad55f8dc") ||
                !g_ascii_strcasecmp(uuid,"00000000-deca-fade-deca-deafdecacafe")) return "iphone";
    }
    const char *name = NULL;
    g_variant_lookup(props,"Name","&s",&name);
    g_autofree char *lower = g_ascii_strdown(name ? name : get_alias(props),-1);
    if (strstr(lower,"iphone")) return "iphone";
    if (strstr(lower,"android") || strstr(lower,"galaxy") || strstr(lower,"pixel") ||
        strstr(lower,"redmi") || strstr(lower,"xiaomi")) return "android";
    return NULL;
}

gboolean ev_bluez_pair_with_confirmation(EvBluez *bluez, const char *device_path,
                                         const char *platform, char **name_out,
                                         EvBluezPairConfirmationFunc confirm,
                                         gpointer user_data, GError **error) {
    g_return_val_if_fail(bluez != NULL && bluez->system_bus != NULL, FALSE);
    if (!g_variant_is_object_path(device_path)) {
        g_set_error_literal(error, bluez_error_quark(), 2, "Bluetooth device path is invalid");
        return FALSE;
    }
    if (!g_str_equal(platform, "iphone") && !g_str_equal(platform, "android")) {
        g_set_error_literal(error, bluez_error_quark(), 2, "Phone platform must be iphone or android");
        return FALSE;
    }
    if (!bluez->pairing_lock_initialized) {
        g_mutex_init(&bluez->pairing_lock);
        bluez->pairing_lock_initialized = TRUE;
    }
    g_mutex_lock(&bluez->pairing_lock);
    PairAgent *agent = NULL;
    guint registration = 0;
    char *agent_path = NULL;
    gboolean paired = FALSE;
    gboolean success = FALSE;
    if (g_str_equal(platform, "iphone")) {
        agent_path = register_pair_agent(bluez, device_path, confirm, user_data, &agent, &registration, error);
        if (agent_path == NULL) goto done;
        GError *connect_error = NULL;
        if (!connect_first_iphone(bluez, device_path, &connect_error)) {
            if (is_auth_rejection(connect_error) || pair_agent_was_denied(agent)) {
                g_propagate_error(error, connect_error);
                goto done;
            }
            /* Some controllers reject Connect before authentication begins.
             * Pair is the explicit compatibility fallback, never the default. */
            g_clear_error(&connect_error);
            if (!pair_direct(bluez, device_path, error)) goto done;
            paired = TRUE;
        } else paired = TRUE;
    } else {
        if (!pair_direct(bluez, device_path, error)) goto done;
        paired = TRUE;
    }
    if (!paired) goto done;
    GError *trust_error = NULL;
    if (!set_property(bluez, device_path, BLUEZ_DEVICE, "Trusted", g_variant_new_boolean(TRUE), &trust_error)) {
        g_propagate_error(error, trust_error);
        goto done;
    }
    GVariant *properties = g_dbus_connection_call_sync(bluez->system_bus, BLUEZ_NAME, device_path, DBUS_PROPERTIES,
        "GetAll", g_variant_new("(s)", BLUEZ_DEVICE), G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE, 5000, NULL, error);
    if (properties == NULL) goto done;
    GVariant *dictionary = NULL;
    g_variant_get(properties, "(@a{sv})", &dictionary);
    const char *name = get_alias(dictionary);
    if (name_out != NULL) *name_out = g_strdup(name);
    g_variant_unref(dictionary);
    g_variant_unref(properties);
    success = TRUE;
done:
    if (agent_path != NULL) unregister_pair_agent(bluez, agent_path, agent, registration);
    g_mutex_unlock(&bluez->pairing_lock);
    return success;
}

gboolean ev_bluez_pair(EvBluez *bluez, const char *device_path, const char *platform,
                       char **name_out, GError **error) {
    return ev_bluez_pair_with_confirmation(bluez, device_path, platform, name_out,
                                           NULL, NULL, error);
}

static int read_gatt_battery(EvBluez *bluez, GVariant *objects, const char *device_path) {
    g_autofree char *prefix = g_strconcat(device_path, "/", NULL);
    GVariantIter iterator;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    int percent = -1;
    g_variant_iter_init(&iterator, objects);
    while (g_variant_iter_next(&iterator, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        if (!g_str_has_prefix(path, prefix)) {
            g_variant_unref(interfaces);
            continue;
        }
        GVariant *ch = get_interfaces(interfaces, "org.bluez.GattCharacteristic1");
        g_variant_unref(interfaces);
        if (ch == NULL) continue;
        const char *uuid = NULL;
        gboolean match = g_variant_lookup(ch, "UUID", "&s", &uuid) &&
                         !g_ascii_strcasecmp(uuid, "00002a19-0000-1000-8000-00805f9b34fb");
        g_variant_unref(ch);
        if (!match) continue;
        /* BlueZ retains Value across disconnects, even when notifications
         * are disabled. Ask the phone for its current Battery Level. */
        g_autoptr(GVariant) reply = g_dbus_connection_call_sync(
            bluez->system_bus, BLUEZ_NAME, path, "org.bluez.GattCharacteristic1",
            "ReadValue", g_variant_new("(a{sv})", NULL), G_VARIANT_TYPE("(ay)"),
            G_DBUS_CALL_FLAGS_NONE, 800, bluez->cancellable, NULL);
        if (reply) {
            g_autoptr(GVariant) arr = g_variant_get_child_value(reply, 0);
            gsize len = 0;
            const guint8 *bytes = g_variant_get_fixed_array(arr, &len, 1);
            if (len == 1 && bytes[0] <= 100) percent = (int)bytes[0];
        }
        break;
    }
    return percent;
}

static int read_upower_battery(EvBluez *bluez, const char *path, const char *address) {
    GDBusConnection *system_bus = bluez->system_bus;
    g_autoptr(GVariant) list_reply = g_dbus_connection_call_sync(
        system_bus, "org.freedesktop.UPower", "/org/freedesktop/UPower",
        "org.freedesktop.UPower", "EnumerateDevices", NULL,
        G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 1000, bluez->cancellable, NULL);
    if (list_reply == NULL) return -1;
    g_autoptr(GVariant) paths = g_variant_get_child_value(list_reply, 0);
    GVariantIter iter;
    const char *obj_path = NULL;
    g_variant_iter_init(&iter, paths);
    while (g_variant_iter_next(&iter, "&o", &obj_path)) {
        g_autoptr(GVariant) props_reply = g_dbus_connection_call_sync(
            system_bus, "org.freedesktop.UPower", obj_path,
            "org.freedesktop.DBus.Properties", "GetAll",
            g_variant_new("(s)", "org.freedesktop.UPower.Device"),
            G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 1000, bluez->cancellable, NULL);
        if (props_reply == NULL) continue;
        g_autoptr(GVariant) props = g_variant_get_child_value(props_reply, 0);
        guint32 kind = 0;
        gboolean present = FALSE;
        double pct = -1.0;
        if (g_variant_lookup(props, "Type", "u", &kind) && kind == 8 &&
            g_variant_lookup(props, "IsPresent", "b", &present) && present &&
            g_variant_lookup(props, "Percentage", "d", &pct) &&
            pct >= 0.0 && pct <= 100.0) {
            const char *serial = NULL, *native = NULL;
            g_variant_lookup(props, "Serial", "&s", &serial);
            g_variant_lookup(props, "NativePath", "&s", &native);
            if ((native && g_str_equal(native, path)) ||
                (address && ((serial && !g_ascii_strcasecmp(serial, address)) ||
                             (native && !g_ascii_strcasecmp(native, address)))))
                return (int)(pct + 0.5);
        }
    }
    return -1;
}

static gboolean device_status(EvBluez *bluez, GVariant *objects, const char *device_path,
                              gboolean *connected, int *battery_percent, GError **error) {
    g_autofree char *resolved_path = find_device_path_in_objects(objects, device_path);
    const char *live_path = resolved_path != NULL ? resolved_path : device_path;
    GVariant *interfaces = g_variant_lookup_value(objects, live_path, G_VARIANT_TYPE("a{sa{sv}}"));
    if (interfaces == NULL) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Bluetooth device is no longer available");
        return FALSE;
    }
    gboolean is_connected = FALSE;
    const char *address = NULL;
    GVariant *device = get_interfaces(interfaces, BLUEZ_DEVICE);
    if (device != NULL) {
        g_variant_lookup(device, "Address", "&s", &address);
        (void)g_variant_lookup(device, "Connected", "b", &is_connected);
        if (connected != NULL) *connected = is_connected;
    }
    if (battery_percent && is_connected) {
        gboolean resolved = TRUE;
        g_variant_lookup(device, "ServicesResolved", "b", &resolved);
        if (resolved) *battery_percent = read_gatt_battery(bluez, objects, live_path);
        if (*battery_percent < 0) {
            g_autoptr(GVariant) battery = get_interfaces(interfaces, "org.bluez.Battery1");
            guint8 percentage = 0;
            if (battery && g_variant_lookup(battery, "Percentage", "y", &percentage) && percentage <= 100)
                *battery_percent = (int)percentage;
        }
        if (*battery_percent < 0)
            *battery_percent = read_upower_battery(bluez, live_path, address);
    }
    g_clear_pointer(&device, g_variant_unref);
    g_variant_unref(interfaces);
    return TRUE;
}

gboolean ev_bluez_get_device_status(EvBluez *bluez, const char *device_path,
                                    gboolean *connected, int *battery_percent, GError **error) {
    g_return_val_if_fail(g_variant_is_object_path(device_path), FALSE);
    if (connected) *connected = FALSE;
    if (battery_percent) *battery_percent = -1;
    g_autoptr(GVariant) objects = get_managed_objects(bluez, error);
    return objects && device_status(bluez, objects, device_path, connected, battery_percent, error);
}

void ev_bluez_refresh_devices(EvBluez *bluez, GPtrArray *devices) {
    g_autoptr(GVariant) objects = NULL;
    gboolean requested = FALSE;
    for (guint i = 0; i < devices->len; i++) {
        EvDevice *device = g_ptr_array_index(devices, i);
        if (device->is_mock) continue;
        device->battery_percent = -1;
        if (!g_variant_is_object_path(device->id)) continue;
        if (!requested) {
            objects = get_managed_objects(bluez, NULL);
            requested = TRUE;
        }
        if (!objects || g_cancellable_is_cancelled(bluez->cancellable)) continue;
        gboolean connected = FALSE;
        device_status(bluez, objects, device->id, &connected, &device->battery_percent, NULL);
        device->connected = connected;
    }
}

#define EVLINK_MACBOOK_ALIAS "MacBook Pro"

GVariant *ev_bluez_list_adapter_identities(EvBluez *bluez, GError **error) {
    GVariant *objects = get_managed_objects(bluez, error);
    if (objects == NULL) return NULL;
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ossu)"));
    GVariantIter iterator;
    const char *path = NULL;
    GVariant *interfaces = NULL;
    g_variant_iter_init(&iterator, objects);
    while (g_variant_iter_next(&iterator, "{&o@a{sa{sv}}}", &path, &interfaces)) {
        GVariant *properties = get_interfaces(interfaces, BLUEZ_ADAPTER);
        if (properties != NULL) {
            const char *alias = NULL;
            const char *name = NULL;
            guint32 device_class = 0;
            if (!g_variant_lookup(properties, "Alias", "&s", &alias)) alias = "";
            if (!g_variant_lookup(properties, "Name", "&s", &name)) name = "";
            (void)g_variant_lookup(properties, "Class", "u", &device_class);
            g_variant_builder_add(&builder, "(ossu)", path, alias, name, device_class);
            g_variant_unref(properties);
        }
        g_variant_unref(interfaces);
    }
    g_variant_unref(objects);
    return g_variant_builder_end(&builder);
}

gboolean ev_bluez_prepare_macbook_identity(EvBluez *bluez, GError **error) {
    GVariant *adapters = ev_bluez_list_adapter_identities(bluez, error);
    if (adapters == NULL) return FALSE;
    GVariantIter iterator;
    const char *path = NULL;
    const char *alias = NULL;
    const char *name = NULL;
    guint32 device_class = 0;
    gboolean ok = TRUE;
    g_variant_iter_init(&iterator, adapters);
    while (g_variant_iter_next(&iterator, "(&o&s&su)", &path, &alias, &name, &device_class)) {
        (void)name;
        (void)device_class;
        if (g_str_equal(alias, EVLINK_MACBOOK_ALIAS)) continue;
        if (!set_property(bluez, path, BLUEZ_ADAPTER, "Alias",
                          g_variant_new_string(EVLINK_MACBOOK_ALIAS), error)) {
            ok = FALSE;
            break;
        }
    }
    g_variant_unref(adapters);
    return ok;
}
