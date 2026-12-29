#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

#define ADAPTER_PATH "/org/bluez/hci0"
#define DEVICE_PATH ADAPTER_PATH "/dev_11_22_33_44_55_66"
#define TEST_PATH "/org/evlink/Test"

typedef struct {
    GDBusConnection *bus;
    char *log_path;
    gboolean connected;
    gboolean drop_after_connect;
    guint drop_source;
} FakeBluez;

static void log_call(FakeBluez *fake, const char *call) {
    FILE *file = fopen(fake->log_path, "a");
    if (file == NULL) return;
    fprintf(file, "%s\n", call);
    fflush(file);
    fclose(file);
}

static void emit_connected(FakeBluez *fake, gboolean connected) {
    fake->connected = connected;
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&changed, "{sv}", "Connected", g_variant_new_boolean(connected));
    GVariantBuilder invalidated;
    g_variant_builder_init(&invalidated, G_VARIANT_TYPE("as"));
    g_dbus_connection_emit_signal(fake->bus, NULL, DEVICE_PATH, "org.freedesktop.DBus.Properties",
        "PropertiesChanged",
        g_variant_new("(s@a{sv}@as)", "org.bluez.Device1",
                      g_variant_builder_end(&changed), g_variant_builder_end(&invalidated)),
        NULL);
}

static void get_managed_objects(GDBusConnection *connection, const char *sender,
                                const char *object_path, const char *interface_name,
                                const char *method_name, GVariant *parameters,
                                GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    (void)method_name; (void)parameters;
    FakeBluez *fake = user_data;
    GVariantBuilder adapter_ifaces;
    g_variant_builder_init(&adapter_ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
    g_variant_builder_add(&adapter_ifaces, "{s@a{sv}}", "org.bluez.Adapter1",
        g_variant_new_parsed("{'Alias': <'MacBook Pro'>, 'Name': <'testuser'>, "
                             "'Address': <'11:22:33:44:55:66'>, 'Powered': <true>, "
                             "'Discovering': <false>, 'Class': <uint32 0x005c010c>}"));
    g_variant_builder_add(&adapter_ifaces, "{s@a{sv}}", "org.bluez.LEAdvertisingManager1",
        g_variant_new_parsed("{'SupportedInstances': <byte 12>, 'ActiveInstances': <byte 0>}"));
    GVariantBuilder device_ifaces;
    g_variant_builder_init(&device_ifaces, G_VARIANT_TYPE("a{sa{sv}}"));
    GVariantBuilder device;
    g_variant_builder_init(&device, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&device, "{sv}", "Address", g_variant_new_string("11:22:33:44:55:66"));
    g_variant_builder_add(&device, "{sv}", "Adapter", g_variant_new_object_path(ADAPTER_PATH));
    g_variant_builder_add(&device, "{sv}", "Alias", g_variant_new_string("TESTPHONE"));
    g_variant_builder_add(&device, "{sv}", "Name", g_variant_new_string("TESTPHONE"));
    g_variant_builder_add(&device, "{sv}", "Paired", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&device, "{sv}", "Connected", g_variant_new_boolean(fake->connected));
    g_variant_builder_add(&device, "{sv}", "Trusted", g_variant_new_boolean(TRUE));
    g_variant_builder_add(&device_ifaces, "{s@a{sv}}", "org.bluez.Device1",
                          g_variant_builder_end(&device));
    GVariantBuilder objects;
    g_variant_builder_init(&objects, G_VARIANT_TYPE("a{oa{sa{sv}}}"));
    g_variant_builder_add(&objects, "{o@a{sa{sv}}}", ADAPTER_PATH,
                          g_variant_builder_end(&adapter_ifaces));
    g_variant_builder_add(&objects, "{o@a{sa{sv}}}", DEVICE_PATH,
                          g_variant_builder_end(&device_ifaces));
    g_dbus_method_invocation_return_value(invocation,
        g_variant_new("(@a{oa{sa{sv}}})", g_variant_builder_end(&objects)));
}

static gboolean drop_after_connect_cb(gpointer data) {
    FakeBluez *fake = data;
    fake->drop_source = 0;
    if (fake->connected) {
        log_call(fake, "rapid-drop");
        emit_connected(fake, FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void device_call(GDBusConnection *connection, const char *sender, const char *object_path,
                        const char *interface_name, const char *method_name, GVariant *parameters,
                        GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)parameters;
    FakeBluez *fake = user_data;
    if (g_str_equal(method_name, "Connect")) {
        log_call(fake, "connect");
        emit_connected(fake, TRUE);
        if (fake->drop_after_connect) {
            if (fake->drop_source != 0) g_source_remove(fake->drop_source);
            fake->drop_source = g_timeout_add(180, drop_after_connect_cb, fake);
        }
    } else if (g_str_equal(method_name, "Disconnect")) {
        log_call(fake, "disconnect");
        emit_connected(fake, FALSE);
    }
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static void adapter_call(GDBusConnection *connection, const char *sender, const char *object_path,
                         const char *interface_name, const char *method_name, GVariant *parameters,
                         GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name; (void)parameters;
    FakeBluez *fake = user_data;
    if (g_str_equal(method_name, "RegisterAdvertisement")) {
        log_call(fake, "advertise");
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(method_name, "UnregisterAdvertisement")) {
        log_call(fake, "unadvertise");
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
                                               "Unsupported test method");
}

static void test_call(GDBusConnection *connection, const char *sender, const char *object_path,
                      const char *interface_name, const char *method_name, GVariant *parameters,
                      GDBusMethodInvocation *invocation, gpointer user_data) {
    (void)connection; (void)sender; (void)object_path; (void)interface_name;
    FakeBluez *fake = user_data;
    if (g_str_equal(method_name, "SimulateResume")) {
        g_dbus_connection_emit_signal(fake->bus, NULL, "/org/freedesktop/login1",
            "org.freedesktop.login1.Manager", "PrepareForSleep",
            g_variant_new("(b)", FALSE), NULL);
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(method_name, "SetDropAfterConnect")) {
        gboolean enabled = FALSE;
        g_variant_get(parameters, "(b)", &enabled);
        fake->drop_after_connect = enabled;
        if (!enabled && fake->drop_source != 0) {
            g_source_remove(fake->drop_source);
            fake->drop_source = 0;
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    if (g_str_equal(method_name, "DropConnection")) {
        if (fake->connected) {
            log_call(fake, "drop");
            emit_connected(fake, FALSE);
        }
        g_dbus_method_invocation_return_value(invocation, g_variant_new("()"));
        return;
    }
    g_dbus_method_invocation_return_dbus_error(invocation, "org.bluez.Error.NotSupported",
                                               "Unsupported test method");
}

static const GDBusInterfaceVTable object_manager_vtable = {.method_call = get_managed_objects};
static const GDBusInterfaceVTable device_vtable = {.method_call = device_call};
static const GDBusInterfaceVTable adapter_vtable = {.method_call = adapter_call};
static const GDBusInterfaceVTable test_vtable = {.method_call = test_call};

static gboolean request_name(GDBusConnection *bus, const char *name, GError **error) {
    GVariant *reply = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus",
        "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName",
        g_variant_new("(su)", name, 0U), G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE,
        3000, NULL, error);
    if (reply == NULL) return FALSE;
    guint32 result = 0;
    g_variant_get(reply, "(u)", &result);
    g_variant_unref(reply);
    if (result != 1u && result != 4u) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "Could not own %s", name);
        return FALSE;
    }
    return TRUE;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        g_printerr("usage: %s LOG_PATH\n", argv[0]);
        return 2;
    }
    GError *error = NULL;
    FakeBluez fake = {.log_path = argv[1]};
    g_file_set_contents(fake.log_path, "", 0, NULL);
    fake.bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (fake.bus == NULL || !request_name(fake.bus, "org.bluez", &error) ||
        !request_name(fake.bus, "org.freedesktop.login1", &error)) {
        g_printerr("fake-bluez: %s\n", error != NULL ? error->message : "failed");
        return 1;
    }
    const char *object_manager_xml =
        "<node><interface name='org.freedesktop.DBus.ObjectManager'>"
        "<method name='GetManagedObjects'>"
        "<arg name='objects' type='a{oa{sa{sv}}}' direction='out'/>"
        "</method></interface></node>";
    const char *device_xml =
        "<node><interface name='org.bluez.Device1'>"
        "<method name='Connect'/><method name='Disconnect'/>"
        "</interface></node>";
    const char *adapter_xml =
        "<node><interface name='org.bluez.LEAdvertisingManager1'>"
        "<method name='RegisterAdvertisement'><arg type='o' direction='in'/>"
        "<arg type='a{sv}' direction='in'/></method>"
        "<method name='UnregisterAdvertisement'><arg type='o' direction='in'/></method>"
        "</interface></node>";
    const char *test_xml =
        "<node><interface name='org.evlink.Test'>"
        "<method name='SimulateResume'/>"
        "<method name='SetDropAfterConnect'><arg type='b' direction='in'/></method>"
        "<method name='DropConnection'/>"
        "</interface></node>";
    GDBusNodeInfo *om_node = g_dbus_node_info_new_for_xml(object_manager_xml, &error);
    GDBusNodeInfo *dev_node = g_dbus_node_info_new_for_xml(device_xml, &error);
    GDBusNodeInfo *adapter_node = g_dbus_node_info_new_for_xml(adapter_xml, &error);
    GDBusNodeInfo *test_node = g_dbus_node_info_new_for_xml(test_xml, &error);
    guint om_id = 0;
    guint dev_id = 0;
    guint adapter_id = 0;
    guint test_id = 0;
    if (error == NULL)
        om_id = g_dbus_connection_register_object(fake.bus, "/",
            om_node->interfaces[0], &object_manager_vtable, &fake, NULL, &error);
    if (error == NULL)
        dev_id = g_dbus_connection_register_object(fake.bus, DEVICE_PATH,
            dev_node->interfaces[0], &device_vtable, &fake, NULL, &error);
    if (error == NULL)
        adapter_id = g_dbus_connection_register_object(fake.bus, ADAPTER_PATH,
            adapter_node->interfaces[0], &adapter_vtable, &fake, NULL, &error);
    if (error == NULL)
        test_id = g_dbus_connection_register_object(fake.bus, TEST_PATH,
            test_node->interfaces[0], &test_vtable, &fake, NULL, &error);
    if (error != NULL) {
        g_printerr("fake-bluez: %s\n", error->message);
        return 1;
    }
    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_print("fake-bluez ready\n");
    fflush(stdout);
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
    (void)om_id; (void)dev_id; (void)adapter_id; (void)test_id;
    g_dbus_node_info_unref(om_node);
    g_dbus_node_info_unref(dev_node);
    g_dbus_node_info_unref(adapter_node);
    g_dbus_node_info_unref(test_node);
    g_object_unref(fake.bus);
    return 0;
}
