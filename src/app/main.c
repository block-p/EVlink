#include "evlink/ipc.h"
#include "evlink/ui.h"

#include <stdio.h>

int main(void) {
    GError *error = NULL;
    GDBusConnection *connection = evlink_bus_connect(&error);
    if (connection == NULL) {
        g_printerr("EVlink cannot connect to its session D-Bus service: %s\n"
                   "Start ./build/debug/evlinkd, then launch EVlink again.\n", error->message);
        g_error_free(error);
        return 1;
    }
    int result = evlink_ui_run(connection);
    g_object_unref(connection);
    return result;
}
