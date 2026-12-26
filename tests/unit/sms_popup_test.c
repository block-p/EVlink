#include "../../src/daemon/alerts.c"

#ifdef HAVE_XTEST
#include <gdk/gdkx.h>
#include <X11/extensions/XTest.h>

static void pump_events(void) {
    gint64 end=g_get_monotonic_time()+100*G_TIME_SPAN_MILLISECOND;
    do {
        while (g_main_context_iteration(NULL,FALSE)) {}
        g_usleep(1000);
    } while (g_get_monotonic_time()<end);
}

static void click_widget(GtkWidget *widget) {
    pump_events();
    GtkWidget *window=gtk_widget_get_toplevel(widget);
    int x,y,dx,dy;
    gdk_window_get_origin(gtk_widget_get_window(window),&x,&y);
    g_assert_true(gtk_widget_translate_coordinates(widget,window,
        gtk_widget_get_allocated_width(widget)/2,gtk_widget_get_allocated_height(widget)/2,&dx,&dy));
    Display *display=GDK_DISPLAY_XDISPLAY(gtk_widget_get_display(window));
    XTestFakeMotionEvent(display,-1,x+dx,y+dy,0);
    XTestFakeButtonEvent(display,1,True,0);
    XTestFakeButtonEvent(display,1,False,0);
    XSync(display,False);
    pump_events();
}

static void test_popup_controls(void) {
    EvlinkService service = {0};
    alert_sms(&service,"fake-iphone","12345","Alice","Verification code: 123456","20261222T123000");
    GList *header=gtk_container_get_children(GTK_CONTAINER(notice.header));
    GtkWidget *reply=g_list_last(header)->data;
    g_list_free(header);
    click_widget(reply);
    g_assert_true(gtk_widget_get_visible(notice.composer));
    gtk_entry_set_text(GTK_ENTRY(notice.entry),"Draft");
    GList *buttons=gtk_container_get_children(GTK_CONTAINER(notice.actions));
    click_widget(buttons->data);
    g_list_free(buttons);
    g_autofree char *code=gtk_clipboard_wait_for_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD));
    g_assert_cmpstr(code,==,"123456");
    g_assert_cmpuint(notice.timer,==,0);
    g_assert_cmpstr(gtk_entry_get_text(GTK_ENTRY(notice.entry)),==,"Draft");

    click_widget(notice.entry);
    g_assert_nonnull(notice.window);
    click_widget(notice.body_label);
    g_assert_null(notice.window);

    create(&call,&service,"fake-call");
    content(&call,"Incoming call","Alice",NULL);
    gtk_widget_show_all(call.window);
    click_widget(call.status);
    g_assert_false(gtk_widget_get_visible(call.window));
    alerts_clear();
}
#endif

static void test_sms_popup(void) {
    EvlinkService service = {0};
    const char *preview = "Here is a long message with a preview…";
    const char *full = "Here is a long message with a preview and the rest of the text.";
    EvPhoneNotification e = {
        .source=EV_NOTIFICATION_SOURCE_IOS_ANCS, .event=EV_NOTIFICATION_ADDED,
        .app_identifier="com.apple.MobileSMS", .device_id="fake-iphone",
        .remote_id="123", .date="20261222T123000", .title="Alice", .body=preview
    };
    alert_phone(&service,&e);
    g_assert_nonnull(notice.window);
    g_autoptr(GtkWidget) first=g_object_ref(notice.window);
    guint timer=notice.timer;
    e.event=EV_NOTIFICATION_MODIFIED;
    e.body=full;
    alert_phone(&service,&e);
    g_assert_true(notice.window==first);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(notice.body_label)),==,full);
    alert_sms(&service,e.device_id,"12345","Alice","Here is a long message",e.date);
    g_assert_true(notice.window==first);
    g_assert_cmpuint(notice.timer,==,timer);
    g_assert_nonnull(notice.entry);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(notice.body_label)),==,full);
    close_card(&notice);
    alert_phone(&service,&e);
    g_assert_null(notice.window);

    e.remote_id="124";
    e.date="20261222T123005";
    e.event=EV_NOTIFICATION_ADDED;
    alert_phone(&service,&e);
    g_assert_nonnull(notice.window);
    close_card(&notice);
    alert_sms(&service,e.device_id,"12345","Alice",preview,e.date);
    g_assert_null(notice.window);
    alert_sms(&service,"other-phone","12345","Alice",preview,e.date);
    g_assert_nonnull(notice.window);
    alerts_clear();

    alert_sms(&service,e.device_id,"12345","Alice",preview,e.date);
    g_autoptr(GtkWidget) map=g_object_ref(notice.window);
    alert_phone(&service,&e);
    g_assert_true(notice.window==map);
    /* A recent inbox sync must never delay an unrelated live message. */
    e.remote_id="125";
    e.date="20261222T123010";
    e.body="Another message";
    alert_phone(&service,&e);
    g_assert_nonnull(notice.window);
    g_assert_true(gtk_widget_get_mapped(notice.window));
    g_assert_true(notice.window!=map);
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(notice.body_label)),==,e.body);
    g_autoptr(GtkWidget) live=g_object_ref(notice.window);
    alert_sms(&service,e.device_id,"12345","Alice",e.body,e.date);
    g_assert_true(notice.window==live);
    g_assert_nonnull(notice.entry);

    e.remote_id="126";
    e.date="20261222T123015";
    e.body=NULL;
    alert_phone(&service,&e);
    g_assert_nonnull(notice.window);
    g_assert_true(notice.window!=live);
    g_autoptr(GtkWidget) hidden=g_object_ref(notice.window);
    e.body="Verification code: 123456";
    alert_phone(&service,&e);
    g_assert_true(notice.window==hidden);
    g_assert_cmpstr(notice.otp,==,"123456");
    g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(notice.body_label)),==,e.body);
    alerts_clear();
}

int main(int argc,char **argv) {
    g_test_init(&argc,&argv,NULL);
    alerts_init();
    g_assert_true(ready);
    g_test_add_func("/evlink/sms/iphone-popup",test_sms_popup);
#ifdef HAVE_XTEST
    if (g_getenv("EVLINK_TEST_XVFB")) g_test_add_func("/evlink/sms/popup-controls",test_popup_controls);
#endif
    return g_test_run();
}
