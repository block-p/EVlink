#include "service.h"
#include "evlink/android.h"
#include "evlink/ipc.h"
#include <gtk/gtk.h>

typedef struct {
    GtkWidget *body_label;
    GtkWidget *window,*box,*status,*entry,*actions,*icon,*feedback,*send,*header,*composer;
    char *id,*device,*number,*phase,*stamp,*key,*otp;
    gint64 started;
    guint timer;
    gboolean busy,finished,is_call_notice;
    EvlinkService *service;
} Card;

static Card call,notice;
static gboolean ready;

/* Show whichever arrives first, ANCS or the Bluetooth MAP inbox poll.
 * Remember only recent popups, including ones the user already closed. */
typedef struct {
    char *id,*device,*title,*body,*date,*number;
    gint64 shown;
} SmsPreview;

static GQueue previews = G_QUEUE_INIT;
static guint preview_cleanup;

static void preview_free(gpointer data) {
    SmsPreview *p=data;
    g_free(p->id);
    g_free(p->device);
    g_free(p->title);
    g_free(p->number);
    g_free(p->body);
    g_free(p->date);
    g_free(p);
}

static void prune_previews(void) {
    gint64 cutoff=g_get_monotonic_time()-90*G_USEC_PER_SEC;
    while (previews.head && ((SmsPreview *)previews.head->data)->shown < cutoff)
        preview_free(g_queue_pop_head(&previews));
}

static gboolean expire_previews(gpointer data) {
    (void)data;
    prune_previews();
    if (previews.head) return G_SOURCE_CONTINUE;
    preview_cleanup=0;
    return G_SOURCE_REMOVE;
}

static char *preview_text(const char *text) {
    GString *result=g_string_new(NULL);
    for (const char *p=text; *p; p=g_utf8_next_char(p)) {
        gunichar ch=g_utf8_get_char(p);
        if (!g_unichar_isspace(ch) && g_unichar_type(ch)!=G_UNICODE_FORMAT)
            g_string_append_unichar(result,ch);
    }
    if (g_str_has_suffix(result->str,"…") || g_str_has_suffix(result->str,"..."))
        g_string_truncate(result,result->len-3);
    return g_string_free(result,FALSE);
}

static gboolean same_preview(const char *a,const char *b) {
    if (!*a || !*b) return FALSE;
    if (!strcmp(a,b)) return TRUE;
    /* MAP can truncate the subject long before the ANCS preview ends. */
    const char *shorter=strlen(a)<strlen(b)?a:b;
    return g_utf8_strlen(shorter,-1)>=16 &&
           (g_str_has_prefix(a,b) || g_str_has_prefix(b,a));
}

void alerts_init(void) {
    gdk_set_allowed_backends("x11,wayland");
    ready=gtk_init_check(NULL,NULL);
    if (!ready) return;
    GtkCssProvider *css=gtk_css_provider_new();
    gtk_css_provider_load_from_data(css,
        "window {background:transparent;} #panel {background:rgba(32,33,39,.98);"
        "border-radius:16px;border:1px solid rgba(255,255,255,.16);padding:12px 14px;}"
        "label {color:#f7f7fa;font:14px Sans;} #title {font:bold 15px Sans;}"
        "#body {color:#ececf1;} #meta {color:#c4c6d1;font:13px Sans;}"
        ".rtl {font-family:\"Vazirmatn\",\"Noto Sans Arabic\",\"Noto Naskh Arabic\",Sans;}"
        "label.rtl {font-size:17px;} #title.rtl {font-size:18px;font-weight:bold;}"
        "#body.rtl {font-size:17px;} #meta.rtl {font-size:14px;}"
        "#phoneIcon,#smsIcon,#appIcon {border-radius:11px;color:white;}"
        "#phoneIcon,#smsIcon {background:linear-gradient(#48db79,#13974c);}"
        "#appIcon {background:linear-gradient(#54b8ff,#2761da);}"
        "#live {color:#71e59e;font:13px Sans;}"
        "button {border:none;box-shadow:none;background:#42434c;color:white;"
        "border-radius:10px;padding:3px 14px;min-height:30px;text-shadow:none;}"
        "button label {font:bold 13px Sans;} button.rtl label {font-size:15px;font-weight:bold;}"
        "button:hover {opacity:.86;} button:active {opacity:.7;}"
        "button:disabled {opacity:.55;} #sending {color:#b4d7ff;}"
        "#accepted {color:#75ed9d;} #failed {color:#ff9792;} #unknown {color:#ffd27a;}"
        "#yes {background:#11743e;} #no {background:#b82936;} #blue {background:#0963cc;}"
        "entry {background:#303138;color:white;caret-color:#83bdff;box-shadow:none;"
        "border:1px solid #52535d;border-radius:11px;padding:2px 11px;min-height:30px;}"
        "entry.rtl {font-size:16px;}"
        "entry:focus {border-color:#72b4ff;} entry placeholder {color:#bdbec9;}",-1,NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),GTK_STYLE_PROVIDER(css),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);
}

static void place_notice(void);

static void close_card(Card *c) {
    if (c->timer) g_source_remove(c->timer);
    if (c->window) gtk_widget_destroy(c->window);
    g_free(c->stamp); g_free(c->key);
    g_free(c->id); g_free(c->device); g_free(c->number); g_free(c->phase); g_free(c->otp);
    *c=(Card){0};
    if (c==&call) place_notice();
}

void alerts_clear(void) {
    close_card(&notice);
    close_card(&call);
    g_clear_handle_id(&preview_cleanup,g_source_remove);
    g_queue_clear_full(&previews,preview_free);
}

static gboolean expire(gpointer data) {
    Card *c=data;
    c->timer=0;
    close_card(c);
    return G_SOURCE_REMOVE;
}

static gboolean has_arabic_script(const char *text) {
    if (!text) return FALSE;
    for (const char *p = text; *p; p = g_utf8_next_char(p)) {
        gunichar cp = g_utf8_get_char(p);
        if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
            (cp >= 0x08A0 && cp <= 0x08FF) || (cp >= 0xFB50 && cp <= 0xFDFF) ||
            (cp >= 0xFE70 && cp <= 0xFEFF))
            return TRUE;
    }
    return FALSE;
}

static void apply_rtl_style(GtkWidget *w,const char *text) {
    GtkStyleContext *ctx=gtk_widget_get_style_context(w);
    if (has_arabic_script(text)) gtk_style_context_add_class(ctx,"rtl");
    else gtk_style_context_remove_class(ctx,"rtl");
}

static GtkWidget *label(GtkWidget *box,const char *text,const char *style) {
    GtkWidget *w=gtk_label_new(text);
    gtk_widget_set_name(w,style);
    apply_rtl_style(w,text);
    if (text && pango_layout_get_direction(gtk_label_get_layout(GTK_LABEL(w)),0)==PANGO_DIRECTION_RTL)
        gtk_widget_set_direction(w,GTK_TEXT_DIR_RTL);
    gtk_label_set_xalign(GTK_LABEL(w),0);
    gtk_label_set_max_width_chars(GTK_LABEL(w),30);
    gtk_label_set_ellipsize(GTK_LABEL(w),PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box),w,TRUE,TRUE,0);
    return w;
}

static void position(GtkWidget *w,GtkAllocation *alloc,gpointer data) {
    GdkDisplay *display=gtk_widget_get_display(w);
    GdkMonitor *m=gdk_display_get_primary_monitor(display);
    if (!m) m=gdk_display_get_monitor(display,0);
    if (!m) return;
    GdkRectangle area;
    gdk_monitor_get_workarea(m,&area);
    int x=area.x+MAX(0,area.width-alloc->width-16);
    int y=area.y+16;
    if (data==&notice && call.window && gtk_widget_get_visible(call.window))
        y+=gtk_widget_get_allocated_height(call.window)+12;
    gtk_window_move(GTK_WINDOW(w),x,y);
    if (data==&call) place_notice();
}

static void place_notice(void) {
    if (!notice.window || !gtk_widget_get_mapped(notice.window)) return;
    GtkAllocation alloc;
    gtk_widget_get_allocation(notice.window,&alloc);
    position(notice.window,&alloc,&notice);
}

static gboolean prevent_delete(GtkWidget *w,GdkEvent *event,gpointer data) {
    (void)w; (void)event;
    if (data==&notice && !notice.busy) close_card(data);
    return TRUE;
}

static gboolean notice_key(GtkWidget *widget,GdkEventKey *event,gpointer data) {
    (void)widget;
    Card *c=data;
    if (event->keyval!=GDK_KEY_Escape) return FALSE;
    if (!c->busy) close_card(c);
    return TRUE;
}

static gboolean card_clicked(GtkWidget *window,GdkEventButton *event,gpointer data) {
    if (event->button!=GDK_BUTTON_PRIMARY) return FALSE;
    /* Child controls can propagate a press before handling the release. */
    for (GtkWidget *w=gtk_get_event_widget((GdkEvent *)event); w && w!=window; w=gtk_widget_get_parent(w))
        if (GTK_IS_BUTTON(w) || GTK_IS_ENTRY(w)) return FALSE;
    Card *c=data;
    if (c->busy) return TRUE;
    if (c==&call) {
        /* Keep the call identity so state updates don't reopen the banner. */
        g_clear_handle_id(&c->timer,g_source_remove);
        gtk_widget_hide(window);
        place_notice();
    } else close_card(c);
    return TRUE;
}

static void create(Card *c,EvlinkService *service,const char *id) {
    close_card(c);
    c->service=service;
    c->id=g_strdup(id);
    GtkWidget *w=c->window=gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWindow *win=GTK_WINDOW(w);
    gtk_window_set_title(win,"EVlink");
    gtk_window_set_decorated(win,FALSE);
    gtk_window_set_resizable(win,FALSE);
    gtk_window_set_keep_above(win,TRUE);
    gtk_window_set_skip_taskbar_hint(win,TRUE);
    gtk_window_set_skip_pager_hint(win,TRUE);
    gtk_window_set_focus_on_map(win,FALSE);
    gtk_window_set_type_hint(win,GDK_WINDOW_TYPE_HINT_NOTIFICATION);
    GdkVisual *visual=gdk_screen_get_rgba_visual(gtk_widget_get_screen(w));
    if (visual) gtk_widget_set_visual(w,visual);
    if (c==&notice) g_signal_connect(w,"key-press-event",G_CALLBACK(notice_key),c);
    g_signal_connect(w,"delete-event",G_CALLBACK(prevent_delete),c);
    g_signal_connect(w,"size-allocate",G_CALLBACK(position),c);
    c->box=gtk_box_new(GTK_ORIENTATION_VERTICAL,8);
    gtk_widget_set_size_request(c->box,360,-1);
    gtk_widget_set_name(c->box,"panel");
    gtk_container_add(GTK_CONTAINER(w),c->box);
    gtk_widget_add_events(w,GDK_BUTTON_PRESS_MASK);
    g_signal_connect(w,"button-press-event",G_CALLBACK(card_clicked),c);
}

static void reply_status(Card *c,const char *style,const char *text) {
    if (!c->feedback) {
        c->feedback=gtk_label_new(NULL);
        gtk_label_set_line_wrap(GTK_LABEL(c->feedback),TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(c->feedback),42);
        gtk_label_set_xalign(GTK_LABEL(c->feedback),0);
        gtk_box_pack_start(GTK_BOX(c->box),c->feedback,FALSE,FALSE,0);
    }
    gtk_widget_set_name(c->feedback,style);
    gtk_label_set_text(GTK_LABEL(c->feedback),text);
    gtk_widget_show(c->feedback);
}

static void begin_reply(Card *c) {
    if (c->timer) { g_source_remove(c->timer); c->timer=0; }
    c->busy=TRUE;
    gtk_widget_set_sensitive(c->entry,FALSE);
    gtk_widget_set_sensitive(c->send,FALSE);
    gtk_widget_set_sensitive(c->actions,FALSE);
    reply_status(c,"sending","Sending…");
}

static void finish_reply(Card *c,GError *error) {
    c->busy=FALSE;
    gtk_widget_set_sensitive(c->actions,TRUE);
    if (!error) {
        c->finished=TRUE;
        gtk_widget_hide(c->composer);
        reply_status(c,"accepted",c->stamp?"✓  Reply passed to the app":"✓  SMS accepted by phone");
        c->timer=g_timeout_add(4500,expire,c);
        return;
    }
    g_autofree char *remote=g_dbus_error_get_remote_error(error);
    gboolean unknown=!g_strcmp0(remote,"org.evlink.Error.SendUnknownStored") ||
        !g_strcmp0(remote,"org.evlink.Error.SendUnknown") ||
        g_error_matches(error,G_IO_ERROR,G_IO_ERROR_TIMED_OUT) ||
        g_error_matches(error,G_DBUS_ERROR,G_DBUS_ERROR_NO_REPLY) ||
        g_error_matches(error,G_IO_ERROR,G_IO_ERROR_CLOSED) ||
        g_error_matches(error,G_DBUS_ERROR,G_DBUS_ERROR_DISCONNECTED);
    g_dbus_error_strip_remote_error(error);
    reply_status(c,unknown?"unknown":"failed",unknown?
        "Send status unknown. Check your phone before retrying.":
        "Not sent. Your reply is still here.");
    gtk_widget_set_tooltip_text(c->feedback,error->message);
    gtk_widget_set_sensitive(c->entry,TRUE);
    gtk_widget_set_sensitive(c->send,TRUE);
    gtk_button_set_label(GTK_BUTTON(c->send),unknown?"Send again":"Retry");
    if (!unknown) gtk_widget_grab_focus(c->entry);
}

typedef struct { Card *card; GtkWidget *window; } Pending;
static void done(GObject *obj,GAsyncResult *r,gpointer data) {
    Pending *p=data;
    Card *c=p->card;
    g_autoptr(GError) error=NULL;
    g_autoptr(GVariant) result=g_dbus_connection_call_finish(G_DBUS_CONNECTION(obj),r,&error);
    if (p->window==c->window) {
        c->busy=FALSE;
        gtk_widget_set_sensitive(c->actions,TRUE);
        if (c==&notice && c->number) finish_reply(c,error);
        else if (error) {
            g_dbus_error_strip_remote_error(error);
            gtk_label_set_text(GTK_LABEL(c->status),error->message);
            gtk_widget_set_tooltip_text(c->status,error->message);
        } else if (c==&notice) close_card(c);
    }
    g_object_unref(p->window);
    g_free(p);
}

static void android_request(Card *c,const char *body);

static void clicked(GtkButton *button,gpointer data) {
    Card *c=data;
    const char *method=g_object_get_data(G_OBJECT(button),"action");
    if (c->busy) return;
    if (!method) return;
    GVariant *args=NULL;
    if (c==&call) args=g_variant_new("(so)","",c->id);
    else if (!strcmp(method,"Reply") && c->stamp) {
        const char *body=gtk_entry_get_text(GTK_ENTRY(c->entry));
        if (*body) android_request(c,body);
        return;
    }
    else if (c->number) {
        const char *body=gtk_entry_get_text(GTK_ENTRY(c->entry));
        if (!*body) return;
        args=g_variant_new("(oss)",c->device,c->number,body);
        begin_reply(c);
    } else {
        args=g_variant_new("(ss)",c->id,method);
        method="NotificationAction";
    }
    c->busy=TRUE;
    gtk_widget_set_sensitive(c->actions,FALSE);
    Pending *p=g_new0(Pending,1);
    p->card=c; p->window=g_object_ref(c->window);
    g_dbus_connection_call(c->service->connection,EVLINK_BUS_NAME,EVLINK_OBJECT_PATH,EVLINK_INTERFACE,
        method,args,G_VARIANT_TYPE("()"),G_DBUS_CALL_FLAGS_NONE,c==&call?18000:135000,NULL,done,p);
}

static void submit_reply(GtkEntry *entry,gpointer data) {
    Card *c=data;
    if (!c->busy && !c->finished && c->send && *gtk_entry_get_text(entry) &&
        (!c->feedback || strcmp(gtk_widget_get_name(c->feedback),"unknown")))
        gtk_button_clicked(GTK_BUTTON(c->send));
}

static void action(Card *c,const char *text,const char *style,const char *method) {
    GtkWidget *w=gtk_button_new_with_label(text);
    if (c->entry && method && (!strcmp(method,"SendMessage") || !strcmp(method,"Reply"))) {
        c->send=w;
        g_signal_connect(c->entry,"activate",G_CALLBACK(submit_reply),c);
    }
    gtk_widget_set_name(w,style);
    apply_rtl_style(w,text);
    g_object_set_data(G_OBJECT(w),"action",(gpointer)method);
    g_signal_connect(w,"clicked",G_CALLBACK(clicked),c);
    if (w==c->send) {
        gtk_box_pack_end(GTK_BOX(c->composer),w,FALSE,FALSE,0);
        gtk_widget_show_all(w);
    }
    else {
        gtk_box_pack_start(GTK_BOX(c->actions),w,TRUE,TRUE,0);
        gtk_widget_show_all(w);
        gtk_widget_show(c->actions);
    }
}

static void load_identity(Card *c,const char *prefix) {
    g_autofree char *file=g_strconcat(prefix,".png",NULL);
    g_autoptr(GdkPixbuf) image=gdk_pixbuf_new_from_file_at_scale(file,42,42,TRUE,NULL);
    if (image) {
        gtk_widget_set_name(c->icon,"appImage");
        gtk_image_set_from_pixbuf(GTK_IMAGE(c->icon),image);
    }
    if (c==&notice && !c->number && !c->busy) {
        g_autofree char *namefile=g_strconcat(prefix,".name",NULL);
        g_autofree char *name=NULL;
        if (g_file_get_contents(namefile,&name,NULL,NULL) && *name && g_utf8_validate(name,-1,NULL)) {
            gtk_label_set_text(GTK_LABEL(c->status),name);
            apply_rtl_style(c->status,name);
        }
    }
}

static void identity_ready(GObject *source,GAsyncResult *r,gpointer data) {
    GtkWidget *w=data;
    g_subprocess_wait_finish(G_SUBPROCESS(source),r,NULL);
    if (notice.window==w) load_identity(&notice,g_object_get_data(G_OBJECT(w),"prefix"));
    g_object_unref(w);
}

static void identity(Card *c,const char *device,const char *bundle) {
    if (!device || !bundle || !*bundle) return;
    g_autofree char *prefix=ev_app_prefix(device,bundle);
    load_identity(c,prefix);
    if (c!=&notice || c->number || !g_str_has_prefix(device,"/org/bluez/")) return;
    g_autofree char *file=g_strconcat(prefix,".png",NULL);
    if (g_file_test(file,G_FILE_TEST_EXISTS)) return;
    g_autofree char *exe=g_file_read_link("/proc/self/exe",NULL);
    if (!exe) return;
    g_autofree char *dir=g_path_get_dirname(exe);
    g_autofree char *helper=g_build_filename(dir,!strcmp(dir,"/usr/bin")?"../libexec/evlink/phone-icon.py":"phone-icon.py",NULL);
    g_autoptr(GSubprocess) proc=g_subprocess_new(G_SUBPROCESS_FLAGS_STDERR_SILENCE,NULL,
        "timeout","8","python3","-I",helper,device,bundle,prefix,NULL);
    if (proc) {
        g_object_set_data_full(G_OBJECT(c->window),"prefix",g_strdup(prefix),g_free);
        g_subprocess_wait_async(proc,NULL,identity_ready,g_object_ref(c->window));
    }
}

static void content(Card *c,const char *meta,const char *title,const char *body) {
    GtkWidget *row=c->header=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);
    gtk_box_pack_start(GTK_BOX(c->box),row,FALSE,FALSE,0);
    GtkWidget *inner=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,12);
    gtk_box_pack_start(GTK_BOX(row),inner,TRUE,TRUE,0);
    c->icon=gtk_image_new_from_icon_name(c==&call?"call-start-symbolic":c->number?"mail-unread-symbolic":"preferences-system-notifications-symbolic",GTK_ICON_SIZE_LARGE_TOOLBAR);
    gtk_widget_set_name(c->icon,c==&call?"phoneIcon":c->number?"smsIcon":"appIcon");
    gtk_widget_set_size_request(c->icon,42,42);
    gtk_image_set_pixel_size(GTK_IMAGE(c->icon),25);
    gtk_widget_set_valign(c->icon,GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(inner),c->icon,FALSE,FALSE,0);
    GtkWidget *copy=gtk_box_new(GTK_ORIENTATION_VERTICAL,3);
    gtk_box_pack_start(GTK_BOX(inner),copy,TRUE,TRUE,0);
    c->status=label(copy,meta,"meta");
    if (title && *title) label(copy,title,"title");
    if (body && *body) {
        GtkLabel *l=GTK_LABEL(label(copy,body,"body"));
        c->body_label=GTK_WIDGET(l);
        gtk_label_set_line_wrap(l,TRUE);
        gtk_label_set_line_wrap_mode(l,PANGO_WRAP_WORD_CHAR);
        gtk_label_set_lines(l,3);
    }
    c->actions=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,8);
    gtk_widget_set_no_show_all(c->actions,TRUE);
    gtk_box_pack_end(GTK_BOX(c->box),c->actions,FALSE,FALSE,0);
}

static gboolean tick(gpointer data) {
    Card *c=data;
    int seconds=(int)((g_get_monotonic_time()-c->started)/G_USEC_PER_SEC);
    char text[64];
    g_snprintf(text,sizeof text,"●   On call    %02d:%02d",seconds/60,seconds%60);
    gtk_label_set_text(GTK_LABEL(c->status),text);
    return G_SOURCE_CONTINUE;
}

static void destroy_child(GtkWidget *child,gpointer data) { (void)data; gtk_widget_destroy(child); }

void alert_call(EvlinkService *service) {
    if (!ready || service->stopping) return;
    g_autoptr(GPtrArray) calls=ev_call_manager_list(service->calls);
    EvCall *best=NULL;
    for (guint i=0;i<calls->len;i++) {
        EvCall *v=g_ptr_array_index(calls,i);
        if (!v->state || g_str_equal(v->state,"disconnected")) continue;
        if (!best || g_str_equal(v->state,"active")) best=v;
        if (g_str_equal(v->state,"incoming") || g_str_equal(v->state,"waiting")) {best=v;break;}
    }
    Card *c=&call;
    if (!best) {close_card(c);return;}
    if (!g_strcmp0(c->id,best->path) &&
        (!gtk_widget_get_visible(c->window) || !g_strcmp0(c->phase,best->state))) return;
    gboolean incoming=g_str_equal(best->state,"incoming") || g_str_equal(best->state,"waiting");
    if (g_strcmp0(c->id,best->path)) create(c,service,best->path);
    else {
        if (c->timer) {g_source_remove(c->timer);c->timer=0;}
        gtk_container_foreach(GTK_CONTAINER(c->box), destroy_child,NULL);
        g_free(c->phase);
    }
    c->phase=g_strdup(best->state);
    const char *number=best->number && *best->number?best->number:"Unknown caller";
    g_autofree char *resolved_name=NULL;
    if ((!best->name || !*best->name || !g_strcmp0(best->name,number)) && best->number && *best->number)
        resolved_name=ev_database_find_contact_name(&service->database,service->call_device,best->number);
    const char *caller_name=(best->name && *best->name && g_strcmp0(best->name,number))
        ? best->name : resolved_name;
    gboolean named=caller_name && *caller_name;
    content(c,incoming?"Incoming call":best->state,named?caller_name:number,named?number:NULL);
    g_free(c->device);
    c->device=g_strdup(service->call_device);
    identity(c,service->call_device,"com.apple.mobilephone");
    if (g_str_equal(best->state,"active")) {
        gtk_widget_set_name(c->status,"live");
        c->started=g_get_monotonic_time(); tick(c); c->timer=g_timeout_add_seconds(1,tick,c);
    }
    if (notice.window && notice.is_call_notice) close_card(&notice);
    action(c,incoming?"Decline":"End call","no","Hangup");
    if (incoming) action(c,"Answer","yes","Answer");
    gtk_widget_show_all(c->window);

}

static void editing(GtkEditable *entry,gpointer data) {
    Card *c=data;
    const char *text=gtk_entry_get_text(GTK_ENTRY(entry));
    apply_rtl_style(GTK_WIDGET(entry),text);
    PangoDirection dir=pango_layout_get_direction(gtk_entry_get_layout(GTK_ENTRY(entry)),0);
    gtk_entry_set_alignment(GTK_ENTRY(entry),*text && dir==PANGO_DIRECTION_RTL?1.f:0.f);
    if (c->timer) {g_source_remove(c->timer); c->timer=0;}
}

static void expand_reply(GtkButton *button,gpointer data) {
    Card *c=data;
    if (c->busy || c->finished) return;
    if (c->timer) {g_source_remove(c->timer); c->timer=0;}
    gtk_widget_hide(GTK_WIDGET(button));
    gtk_widget_show(c->composer);
    gtk_window_present(GTK_WINDOW(c->window));
    gtk_widget_grab_focus(c->entry);
}

static void reply_field(Card *c,const char *hint) {
    c->composer=gtk_box_new(GTK_ORIENTATION_HORIZONTAL,8);
    gtk_widget_set_no_show_all(c->composer,TRUE);
    gtk_box_pack_start(GTK_BOX(c->box),c->composer,FALSE,FALSE,0);
    GtkWidget *reply=gtk_button_new_with_label("Reply");
    gtk_widget_set_valign(reply,GTK_ALIGN_CENTER);
    g_signal_connect(reply,"clicked",G_CALLBACK(expand_reply),c);
    gtk_box_pack_end(GTK_BOX(c->header),reply,FALSE,FALSE,0);
    c->entry=gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(c->entry),hint);
    gtk_entry_set_input_hints(GTK_ENTRY(c->entry),GTK_INPUT_HINT_EMOJI);
    g_object_set(c->entry,"show-emoji-icon",TRUE,NULL);
    gtk_widget_show(c->entry);
    gtk_box_pack_start(GTK_BOX(c->composer),c->entry,TRUE,TRUE,0);
    g_signal_connect(c->entry,"changed",G_CALLBACK(editing),c);
}

static void bridge_worker(GTask *task,gpointer obj,gpointer data,GCancellable *cancel) {
    (void)obj; (void)cancel;
    char **args=data;
    GError *error=NULL;
    char *result=ev_android_reply(args[0],args[1],args[2],args[2]?args[3]:NULL,&error);
    if (result) g_task_return_pointer(task,result,g_free);
    else g_task_return_error(task,error);
}

static void bridge_ready(GObject *obj,GAsyncResult *r,gpointer data) {
    Card *c=data;
    g_autoptr(GError) error=NULL;
    g_autofree char *value=g_task_propagate_pointer(G_TASK(r),&error);
    if (obj!=G_OBJECT(c->window)) return;
    if (c->stamp) {
        finish_reply(c,error);
    } else if (value) {
        c->stamp=g_steal_pointer(&value);
        reply_field(c,"Reply…");
        action(c,"Send","blue","Reply");
        gtk_widget_show_all(c->window);
    }
}

static void android_request(Card *c,const char *body) {
    if (body) begin_reply(c);
    GTask *task=g_task_new(c->window,NULL,bridge_ready,c);
    char **args=g_new0(char *,5);
    args[0]=g_strdup(c->device); args[1]=g_strdup(c->key);
    args[2]=g_strdup(c->stamp); args[3]=g_strdup(body);
    g_task_set_task_data(task,args,(GDestroyNotify)g_strfreev);
    g_task_run_in_thread(task,bridge_worker);
    g_object_unref(task);
}

static void copy_otp_clicked(GtkButton *button, gpointer data) {
    Card *c = data;
    if (!c->otp || !*c->otp) return;
    GtkClipboard *clip = gtk_clipboard_get(GDK_SELECTION_CLIPBOARD);
    gtk_clipboard_set_text(clip, c->otp, -1);
    gtk_clipboard_store(clip);
    GtkClipboard *primary = gtk_clipboard_get(GDK_SELECTION_PRIMARY);
    gtk_clipboard_set_text(primary, c->otp, -1);
    g_autofree char *copied = g_strdup_printf("Copied %s", c->otp);
    gtk_button_set_label(button, copied);
    gtk_widget_set_name(GTK_WIDGET(button), "yes");
    if (c->composer && gtk_widget_get_visible(c->composer)) return;
    if (c->timer) g_source_remove(c->timer);
    c->timer = g_timeout_add(900, expire, c);
}

static void add_otp_action(Card *c, const char *body) {
    g_free(c->otp);
    c->otp = ev_extract_otp_code(body);
    if (!c->otp) return;
    g_autofree char *lbl = g_strdup_printf("Copy OTP (%s)", c->otp);
    GtkWidget *w = gtk_button_new_with_label(lbl);
    gtk_widget_set_name(w, "blue");
    g_signal_connect(w, "clicked", G_CALLBACK(copy_otp_clicked), c);
    gtk_box_pack_end(GTK_BOX(c->actions), w, FALSE, FALSE, 0);
    gtk_widget_show_all(w);
    gtk_widget_show(c->actions);
}

static void save_preview(const char *device,const char *id,const char *title,
                         const char *number,const char *date,char *text) {
    SmsPreview *p=g_new0(SmsPreview,1);
    p->id=g_strdup(id);         /* ANCS notification ID, if received */
    p->number=g_strdup(number); /* MAP reply address, if received */
    p->device=g_strdup(device);
    p->date=g_strdup(date);
    p->title=g_strdup(title);
    p->body=text;
    p->shown=g_get_monotonic_time();
    g_queue_push_tail(&previews,p);
    if (!preview_cleanup) preview_cleanup=g_timeout_add_seconds(15,expire_previews,NULL);
    if (previews.length>32) preview_free(g_queue_pop_head(&previews));
}

static gboolean matches_sms(const char *title,const char *name,const char *number,
                            const char *date,const char *stamp,const char *a,const char *b) {
    gboolean sender=title && *title && (!g_strcmp0(title,name) || !g_strcmp0(title,number));
    gboolean same_time=date && *date && !g_strcmp0(date,stamp);
    if (!*a || !*b) return sender && same_time;
    return (sender || same_time) && same_preview(a,b);
}

static gboolean remember_preview(const EvPhoneNotification *e,const char *id) {
    prune_previews();
    g_autofree char *text=preview_text(e->body?e->body:"");
    for (GList *it=previews.tail;it;it=it->prev) {
        SmsPreview *p=it->data;
        if (g_strcmp0(p->device,e->device_id)) continue;
        if (!p->id) {
            if (!matches_sms(e->title,p->title,p->number,e->date,p->date,text,p->body)) continue;
            p->id=g_strdup(id);
            g_free(p->date);
            p->date=g_strdup(e->date);
            return FALSE;
        }
        gboolean same_date=p->date && *p->date && !g_strcmp0(p->date,e->date);
        if (strcmp(p->id,id)) {
            if (!same_date || g_strcmp0(p->title,e->title) || !same_preview(p->body,text)) continue;
        } else if (!same_date && ((p->date && *p->date && e->date && *e->date) ||
                                  !same_preview(p->body,text))) continue;
        if (strlen(text)>strlen(p->body) && (!*p->body || same_preview(p->body,text))) {
            g_free(p->body);
            p->body=g_steal_pointer(&text);
            if (notice.body_label && !g_strcmp0(notice.id,p->id)) {
                gtk_label_set_text(GTK_LABEL(notice.body_label),e->body);
                apply_rtl_style(notice.body_label,e->body);
                if (!notice.otp) add_otp_action(&notice,e->body);
            }
        }
        return FALSE;
    }
    save_preview(e->device_id,id,e->title,NULL,e->date,g_steal_pointer(&text));
    return TRUE;
}

void alert_sms(EvlinkService *service,const char *device,const char *number,const char *name,
               const char *body,const char *stamp) {
    Card *c=&notice;
    if (!ready || (c->window && !c->timer)) return;
    prune_previews();
    gboolean upgrade=FALSE;
    g_autofree char *longer=NULL;
    g_autofree char *text=preview_text(body);
    for (GList *it=previews.tail;it;it=it->prev) {
        SmsPreview *p=it->data;
        if (p->number || g_strcmp0(device,p->device) ||
            !matches_sms(p->title,name,number,p->date,stamp,p->body,text)) continue;
        p->number=g_strdup(number);
        if (g_strcmp0(c->id,p->id) || c->busy) return;
        /* Upgrade the visible preview to a replyable SMS without remapping
         * its window or restarting the expiration timer. */
        upgrade=TRUE;
        if (c->body_label && strlen(p->body)>strlen(text)) {
            longer=g_strdup(gtk_label_get_text(GTK_LABEL(c->body_label)));
            body=longer;
        }
        gtk_container_foreach(GTK_CONTAINER(c->box),destroy_child,NULL);
        g_free(c->id);
        c->id=g_strdup("sms");
        g_clear_pointer(&c->device,g_free);
        c->body_label=NULL;
        break;
    }
    if (!upgrade) {
        save_preview(device,NULL,name,number,stamp,g_steal_pointer(&text));
        create(c,service,"sms");
    }
    c->device=g_strdup(device);
    c->number=g_strdup(number);
    char *out=c->number;
    for (const char *it=number;*it;it++)
        if (!strchr(" ()-.",*it)) *out++=*it;
    *out=0;
    content(c,"Messages",*name?name:number,body);
    identity(c,device,"com.apple.MobileSMS");
    add_otp_action(c,body);
    if (*c->number && strspn(c->number,"+0123456789")==strlen(c->number)) {
        g_autofree char *hint=g_strdup_printf("Reply to %s",number);
        reply_field(c,hint);
        action(c,"Send SMS","blue","SendMessage");
    }
    gtk_widget_show_all(c->window);
    if (!upgrade) c->timer=g_timeout_add_seconds(15,expire,c);
}

static gboolean is_dismiss(const char *label) {
    return label && (!g_ascii_strcasecmp(label,"Clear") || !g_ascii_strcasecmp(label,"Dismiss")
        || !g_ascii_strcasecmp(label,"Close") || !strcmp(label,"پاک کردن") || !strcmp(label,"بستن"));
}

static gboolean is_call_app(const char *app_id) {
    if (!app_id || !*app_id) return FALSE;
    return !g_ascii_strcasecmp(app_id,"com.apple.mobilephone") ||
           !g_ascii_strcasecmp(app_id,"com.google.android.dialer") ||
           !g_ascii_strcasecmp(app_id,"com.samsung.android.incallui") ||
           !g_ascii_strcasecmp(app_id,"com.android.incallui") ||
           !g_ascii_strcasecmp(app_id,"com.android.dialer") ||
           g_str_has_suffix(app_id,".incallui") ||
           g_str_has_suffix(app_id,".dialer");
}

void alert_phone(EvlinkService *service,const EvPhoneNotification *e) {
    Card *c=&notice;
    if (!ready || service->stopping || (c->window && !c->timer)) return;
    if (e->event==EV_NOTIFICATION_REMOVED || e->event==EV_NOTIFICATION_CLEARED || (e->event_flags&4)) return;
    gboolean call_app=is_call_app(e->app_identifier);
    if (call.window && call_app) return;
    g_autofree char *id=g_strdup_printf("%s|%s|%s",ev_notification_source_name(e->source),e->device_id,e->remote_id);
    gboolean sms=e->source==EV_NOTIFICATION_SOURCE_IOS_ANCS && e->app_identifier &&
        !g_ascii_strcasecmp(e->app_identifier,"com.apple.MobileSMS");
    if (sms && !remember_preview(e,id)) return;
    create(c,service,id);
    c->device=g_strdup(e->device_id);
    c->is_call_notice=call_app;
    const char *app=e->app_name && *e->app_name && g_strcmp0(e->app_name,e->app_identifier) &&
        g_ascii_strcasecmp(e->app_name,"Developer App") ? e->app_name : "Phone";
    const char *title=e->title?e->title:"";
    if (!g_strcmp0(title,e->app_identifier) || !g_ascii_strcasecmp(title,"Developer App") ||
        !g_ascii_strcasecmp(title,app)) title="";
    g_autofree char *resolved_title=NULL;
    if (call_app && *title)
        resolved_title=ev_database_find_contact_name(&service->database,e->device_id,title);
    if (resolved_title && *resolved_title) {
        content(c,app,resolved_title,e->body && *e->body?e->body:title);
    } else {
        content(c,app,title,sms && (!e->body || !*e->body)?"New message":e->body);
    }
    identity(c,e->device_id,e->app_identifier);
    const char *neg=e->negative_action_label,*pos=e->positive_action_label;
    gboolean dismiss_neg=is_dismiss(neg),dismiss_pos=is_dismiss(pos);
    add_otp_action(c,e->body);
    if (neg && *neg && !dismiss_neg) action(c,neg,"plain","negative");
    if (pos && *pos && !dismiss_pos) action(c,pos,"blue","positive");
    gtk_widget_show_all(c->window);
    /* Leave time for the 15-second MAP poll to add Reply in place. */
    c->timer=g_timeout_add_seconds(sms?20:9,expire,c);
    if (e->source==EV_NOTIFICATION_SOURCE_ANDROID_ADB) {
        c->key=g_strdup(e->remote_id);
        android_request(c,NULL);
    }
}
