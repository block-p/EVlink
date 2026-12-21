#ifndef EVLINK_MIRRORING_H
#define EVLINK_MIRRORING_H

#include <gio/gio.h>

typedef struct {
    GSubprocess *process;
    GThread *monitor_thread;
    gboolean running;
    char *pin;
    char *message;
} EvMirrorSlot;

typedef struct {
    GMutex lock;
    gboolean lock_initialized;
    EvMirrorSlot ios;
    EvMirrorSlot android;
} EvMirror;

typedef struct {
    guint max_size;
    guint bitrate_mbps;
    guint max_fps;
    gboolean fullscreen;
    gboolean audio, control, clipboard;
} EvAndroidMirrorOptions;

void ev_mirror_init(EvMirror *mirror);
gboolean ev_mirror_start(EvMirror *mirror, const char *platform, const char *device_id,
                         gboolean hls, GError **error);
gboolean ev_mirror_start_android(EvMirror *mirror, const char *device_id,
                                 const EvAndroidMirrorOptions *options, GError **error);
void ev_mirror_stop(EvMirror *mirror);
void ev_mirror_stop_platform(EvMirror *mirror, const char *platform);
gboolean ev_mirror_get_platform_state(EvMirror *mirror, const char *platform, char **state,
                                      char **pin, char **message);
void ev_mirror_get_state(EvMirror *mirror, char **state, char **platform, char **pin, char **message);
void ev_mirror_clear(EvMirror *mirror);

#endif
