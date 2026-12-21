#include "service.h"

#include <glib-unix.h>
#include <signal.h>
#include <stdio.h>

typedef struct {
    GMainLoop *loop;
} DaemonState;

static gboolean stop_loop(gpointer data) {
    DaemonState *state = data;
    g_main_loop_quit(state->loop);
    return G_SOURCE_REMOVE;
}

int main(int argc, char **argv) {
    gboolean show_version = FALSE;
    GOptionEntry options[] = {
        { "version", 'v', 0, G_OPTION_ARG_NONE, &show_version, "Show version", NULL },
        { NULL, 0, 0, 0, NULL, NULL, NULL }
    };
    GOptionContext *context = g_option_context_new("- EVlink background service");
    g_option_context_add_main_entries(context, options, NULL);
    GError *error = NULL;
    if (!g_option_context_parse(context, &argc, &argv, &error)) {
        g_printerr("evlinkd: %s\n", error->message);
        g_error_free(error);
        g_option_context_free(context);
        return 2;
    }
    g_option_context_free(context);
    if (show_version) {
        g_print("evlinkd %s\n", EVLINK_VERSION);
        return 0;
    }
    alerts_init();
    EvlinkService service = {0};
    if (!evlink_service_start(&service, &error)) {
        g_printerr("evlinkd: %s\n", error->message);
        g_error_free(error);
        return 1;
    }
    DaemonState state = { .loop = g_main_loop_new(NULL, FALSE) };
    g_unix_signal_add(SIGTERM, stop_loop, &state);
    g_unix_signal_add(SIGINT, stop_loop, &state);
    g_print("EVlink daemon is running on the session bus.\n");
    g_main_loop_run(state.loop);
    g_main_loop_unref(state.loop);
    evlink_service_stop(&service);
    return 0;
}
