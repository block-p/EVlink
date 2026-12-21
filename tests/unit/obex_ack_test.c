/* A private bus with a fake obexd. No real Bluetooth session is opened. */
#include "../../src/obex/obex.c"
#define SESSION OBEX_ROOT "/client/session1"
#define TRANSFER SESSION "/transfer1"
static gint submissions;

static GDBusMessage *fake_obex(GDBusConnection *bus,GDBusMessage *msg,gboolean incoming,gpointer data) {
    (void)data;
    if (!incoming || g_dbus_message_get_message_type(msg)!=G_DBUS_MESSAGE_TYPE_METHOD_CALL)
        return msg;
    GDBusMessage *reply;
    if (!g_strcmp0(g_dbus_message_get_member(msg),"PushMessage")) {
        int n=g_atomic_int_add(&submissions,1);
        /* Transfer already gone by the time the caller can query it. */
        g_dbus_connection_emit_signal(bus,NULL,n==1?SESSION "/other":TRANSFER,
            PROPERTIES_IFACE,"PropertiesChanged",g_variant_new("(s@a{sv}as)",TRANSFER_IFACE,
            dict_string("Status",n==2?"error":"complete"),NULL),NULL);
        reply=g_dbus_message_new_method_reply(msg);
        g_dbus_message_set_body(reply,g_variant_new("(o@a{sv})",TRANSFER,dict_string("Status","queued")));
    } else {
        reply=g_dbus_message_new_method_error_literal(msg,"org.freedesktop.DBus.Error.UnknownObject","Gone");
    }
    g_dbus_connection_send_message(bus,reply,G_DBUS_SEND_MESSAGE_FLAGS_NONE,NULL,NULL);
    g_object_unref(reply);
    g_object_unref(msg);
    return NULL;
}

static GDBusConnection *connect_test(GTestDBus *test) {
    GDBusConnection *bus=g_dbus_connection_new_for_address_sync(g_test_dbus_get_bus_address(test),
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT|G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
        NULL,NULL,NULL);
    g_assert_nonnull(bus);
    return bus;
}

int main(void) {
    GTestDBus *test=g_test_dbus_new(G_TEST_DBUS_NONE);
    g_test_dbus_up(test);
    GDBusConnection *server=connect_test(test);
    GVariant *name=g_dbus_connection_call_sync(server,"org.freedesktop.DBus","/org/freedesktop/DBus",
        "org.freedesktop.DBus","RequestName",g_variant_new("(su)",OBEX_NAME,0u),G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE,2000,NULL,NULL);
    g_assert_nonnull(name);
    g_variant_unref(name);
    g_dbus_connection_add_filter(server,fake_obex,NULL,NULL);
    EvObexClient client={.map={.bus=connect_test(test),.path=SESSION,.folder_ready=TRUE}};
    for (int i=0;i<3;i++) {
        GError *error=NULL;
        gboolean ok=ev_obex_send_message(&client,"12345","سلام",2000,NULL,&error);
        if (!i) {g_assert_no_error(error);g_assert_true(ok);}
        else {g_assert_false(ok);g_assert_error(error,EV_OBEX_ERROR,EV_OBEX_ERROR_OUTCOME_UNKNOWN);}
        g_clear_error(&error);
        g_assert_cmpint(g_atomic_int_get(&submissions),==,i+1);
    }
    g_object_unref(client.map.bus);
    g_object_unref(server);
    g_test_dbus_down(test);
    g_object_unref(test);
    return 0;
}
