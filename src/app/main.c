#include "evlink/ipc.h"
#include "evlink/ui.h"

#include <stdio.h>

int main(void) {
    GError *error = NULL;
    GDBusConnection *connection = evlink_bus_connect(&error);
    if (connection == NULL) {
        g_printerr("EVlink cannot connect to the session bus: %s\n", error->message);
        g_error_free(error);
        return 1;
    }
    /* D-Bus activates evlinkd for this login and reuses an existing owner. */
    if (!evlink_ipc_get_status(connection, NULL, &error)) {
        g_printerr("EVlink service unavailable: %s\n",error->message);
        g_clear_error(&error);
    }
    int result = evlink_ui_run(connection);
    g_object_unref(connection);
    return result;
}
