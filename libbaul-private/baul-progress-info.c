/* -*- Mode: C; indent-tabs-mode: t; c-basic-offset: 8; tab-width: 8 -*-

   baul-progress-info.h: file operation progress info.

   Copyright (C) 2007 Red Hat, Inc.

   This program is free software; you can redistribute it and/or
   modify it under the terms of the GNU General Public License as
   published by the Free Software Foundation; either version 2 of the
   License, or (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
   General Public License for more details.

   You should have received a copy of the GNU General Public
   License along with this program; if not, write to the
   Free Software Foundation, Inc., 51 Franklin St, Fifth Floor,
   Boston, MA 02110-1301, USA.

   Author: Alexander Larsson <alexl@redhat.com>
*/

#include <config.h>
#include <math.h>
#include <string.h>

#include <libnotify/notify.h>
#include <glib/gi18n.h>
#include <ctk/ctk.h>

#include <eel/eel-glib-extensions.h>

#include "baul-progress-info.h"
#include "baul-global-preferences.h"

enum
{
    CHANGED,
    PROGRESS_CHANGED,
    STARTED,
    FINISHED,
    LAST_SIGNAL
};

/* TODO:
 * Want an icon for the operation.
 * Add and implement cancel button
 */

#define SIGNAL_DELAY_MSEC 100

static guint signals[LAST_SIGNAL] = { 0 };

struct _BaulProgressInfo
{
    GObject parent_instance;

    GCancellable *cancellable;

    char *status;
    char *details;
    double progress;
    gboolean activity_mode;
    gboolean started;
    gboolean finished;
    gboolean paused;

    GSource *idle_source;
    gboolean source_is_now;

    gboolean start_at_idle;
    gboolean finish_at_idle;
    gboolean changed_at_idle;
    gboolean progress_at_idle;
};

struct _BaulProgressInfoClass
{
    GObjectClass parent_class;
};

static GList *active_progress_infos = NULL;

static CtkStatusIcon *status_icon = NULL;
static int n_progress_ops = 0;

/* Box that holds one widget per operation, inside the scrolled
   window of the progress window. */
static CtkWidget *progress_box = NULL;

/* The scrolled window of the progress window; the list of operations
   is scrolled to the bottom when a new operation is added. */
static CtkWidget *progress_scrolled = NULL;

/* External vertical scrollbar of the progress window. It is packed
   outside the scrolled window and it is only shown while the list of
   operations does not fit in the window, so that no column is
   reserved for it (and nothing is covered by it) while it is
   hidden. */
static CtkWidget *progress_vscrollbar = NULL;

G_LOCK_DEFINE_STATIC(progress_info);

G_DEFINE_TYPE (BaulProgressInfo, baul_progress_info, G_TYPE_OBJECT)

GList *
baul_get_all_progress_info (void)
{
    GList *l;

    G_LOCK (progress_info);

    l = g_list_copy_deep (active_progress_infos, (GCopyFunc) g_object_ref, NULL);

    G_UNLOCK (progress_info);

    return l;
}

static void
baul_progress_info_finalize (GObject *object)
{
    BaulProgressInfo *info;

    info = BAUL_PROGRESS_INFO (object);

    g_free (info->status);
    g_free (info->details);
    g_object_unref (info->cancellable);

    if (G_OBJECT_CLASS (baul_progress_info_parent_class)->finalize)
    {
        (*G_OBJECT_CLASS (baul_progress_info_parent_class)->finalize) (object);
    }
}

static void
baul_progress_info_dispose (GObject *object)
{
    BaulProgressInfo *info;

    info = BAUL_PROGRESS_INFO (object);

    G_LOCK (progress_info);

    /* Remove from active list in dispose, since a get_all_progress_info()
       call later could revive the object */
    active_progress_infos = g_list_remove (active_progress_infos, object);

    /* Destroy source in dispose, because the callback
       could come here before the destroy, which should
       ressurect the object for a while */
    if (info->idle_source)
    {
        g_source_destroy (info->idle_source);
        g_source_unref (info->idle_source);
        info->idle_source = NULL;
    }
    G_UNLOCK (progress_info);
}

static void
baul_progress_info_class_init (BaulProgressInfoClass *klass)
{
    GObjectClass *gobject_class = G_OBJECT_CLASS (klass);

    gobject_class->finalize = baul_progress_info_finalize;
    gobject_class->dispose = baul_progress_info_dispose;

    signals[CHANGED] =
        g_signal_new ("changed",
                      BAUL_TYPE_PROGRESS_INFO,
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL, NULL,
                      g_cclosure_marshal_VOID__VOID,
                      G_TYPE_NONE, 0);

    signals[PROGRESS_CHANGED] =
        g_signal_new ("progress-changed",
                      BAUL_TYPE_PROGRESS_INFO,
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL, NULL,
                      g_cclosure_marshal_VOID__VOID,
                      G_TYPE_NONE, 0);

    signals[STARTED] =
        g_signal_new ("started",
                      BAUL_TYPE_PROGRESS_INFO,
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL, NULL,
                      g_cclosure_marshal_VOID__VOID,
                      G_TYPE_NONE, 0);

    signals[FINISHED] =
        g_signal_new ("finished",
                      BAUL_TYPE_PROGRESS_INFO,
                      G_SIGNAL_RUN_LAST,
                      0,
                      NULL, NULL,
                      g_cclosure_marshal_VOID__VOID,
                      G_TYPE_NONE, 0);

}

static gboolean
delete_event (CtkWidget   *widget,
              CdkEventAny *event G_GNUC_UNUSED)
{
    ctk_widget_hide (widget);
    return TRUE;
}

static void
status_icon_activate_cb (CtkStatusIcon *icon G_GNUC_UNUSED,
                         CtkWidget     *progress_window)
{
    if (ctk_widget_get_visible (progress_window))
    {
        ctk_widget_hide (progress_window);
    }
    else
    {
        ctk_window_present (CTK_WINDOW (progress_window));
    }
}

/* Return 85% of the height of the primary monitor: the height that
   the progress window never grows past (see get_progress_window()).
   The percentage is spelled as 85 / 100 to keep it easy to read and
   to change. The geometry of the primary monitor is used, like
   lapiz-close-confirmation-dialog.c does for its own dialogs,
   because the height of the whole screen is deprecated and it spans
   every monitor, which is not a meaningful limit for a window that
   the desktop centers in one monitor. */
static gint
get_max_height (CtkWidget *widget)
{
    CdkRectangle geometry;

    cdk_monitor_get_geometry (cdk_display_get_primary_monitor (ctk_widget_get_display (widget)),
                              &geometry);

    return geometry.height * 85 / 100;
}

/* ctk_window_set_position() computes the centered position only while
   the window is being mapped, and get_progress_window() maps the
   window while it is still empty, before any operation is packed
   into it. Every size change that follows keeps the top left corner
   in place, so the window drifts away from the center as it grows.
   This recenters the window on every allocation instead, with the
   width and height that it actually has, in the workarea of the
   primary monitor, the same monitor and workarea that ctk uses to
   center a window itself. The position is clamped to the workarea,
   so that a window wider or taller than it keeps its top left
   corner at the workarea origin. The recentering only happens while
   the "auto-center-progress-window" key is enabled. */
static void
center_progress_window (CtkWidget *window)
{
    CdkMonitor *monitor;
    CdkRectangle workarea;
    CdkRectangle allocation;
    gint x, y;

    monitor = cdk_display_get_primary_monitor (ctk_widget_get_display (window));
    if (monitor == NULL)
    {
        return;
    }

    cdk_monitor_get_workarea (monitor, &workarea);
    ctk_widget_get_allocation (window, &allocation);

    x = workarea.x + (workarea.width - allocation.width) / 2;
    y = workarea.y + (workarea.height - allocation.height) / 2;

    if (x < workarea.x)
    {
        x = workarea.x;
    }
    if (y < workarea.y)
    {
        y = workarea.y;
    }

    ctk_window_move (CTK_WINDOW (window), x, y);
}

static void
progress_window_size_allocate (CtkWidget    *window,
                               CdkRectangle *allocation G_GNUC_UNUSED,
                               gpointer      user_data G_GNUC_UNUSED)
{
    if (!g_settings_get_boolean (baul_preferences,
                                 BAUL_PREFERENCES_AUTO_CENTER_PROGRESS_WINDOW))
    {
        return;
    }

    center_progress_window (window);
}

static CtkWidget *
get_progress_window (void)
{
    static CtkWidget *progress_window = NULL;
    CtkCssProvider *provider;
    CtkWidget *vbox;
    CtkWidget *scrolled;
    CtkWidget *hbox;

    if (progress_window != NULL)
    {
        return progress_window;
    }

    progress_window = ctk_window_new (CTK_WINDOW_TOPLEVEL);
    ctk_window_set_resizable (CTK_WINDOW (progress_window),
                              FALSE);
    ctk_container_set_border_width (CTK_CONTAINER (progress_window), 10);

    ctk_window_set_title (CTK_WINDOW (progress_window),
                          _("File Operations"));

    ctk_window_set_position (CTK_WINDOW (progress_window),
                             CTK_WIN_POS_CENTER);

    ctk_window_set_icon_name (CTK_WINDOW (progress_window),
                              "system-file-manager");

    vbox = ctk_box_new (CTK_ORIENTATION_VERTICAL, 0);
    ctk_box_set_spacing (CTK_BOX (vbox), 5);
    progress_box = vbox;

    /* The operation widgets are packed inside a scrolled window, so
       that a long list of operations stays usable. The scrolled
       window propagates the natural size of the list, so that the
       window grows with the number of operations up to 85% of the
       height of the primary monitor. Its vertical scrollbar is
       external: the scrolled window neither shows nor reserves a
       column for its own scrollbar, so the list keeps the exact
       width of its contents and nothing covers the cancel buttons
       while there is nothing to scroll. */
    scrolled = ctk_scrolled_window_new (NULL, NULL);
    ctk_scrolled_window_set_policy (CTK_SCROLLED_WINDOW (scrolled),
                                    CTK_POLICY_NEVER,
                                    CTK_POLICY_EXTERNAL);
    ctk_scrolled_window_set_shadow_type (CTK_SCROLLED_WINDOW (scrolled),
                                         CTK_SHADOW_NONE);
    ctk_scrolled_window_set_propagate_natural_width (CTK_SCROLLED_WINDOW (scrolled),
                                                     TRUE);
    ctk_scrolled_window_set_propagate_natural_height (CTK_SCROLLED_WINDOW (scrolled),
                                                      TRUE);
    ctk_scrolled_window_set_max_content_height (CTK_SCROLLED_WINDOW (scrolled),
                                                get_max_height (scrolled));

    ctk_container_add (CTK_CONTAINER (scrolled),
                       vbox);

    /* ctk does not propagate the shadow type of the scrolled window
       to the viewport that it creates automatically for a child
       that cannot scroll by itself, and the default shadow of the
       viewport is a frame. Set it to none explicitly: the only
       frame of the list must be the one of the scrolled window
       itself, which is drawn and hidden together with the
       scrollbar (see the style provider below). */
    ctk_viewport_set_shadow_type (CTK_VIEWPORT (ctk_bin_get_child (CTK_BIN (scrolled))),
                                  CTK_SHADOW_NONE);

    /* The external vertical scrollbar shares the adjustment of the
       viewport, so scrolling it scrolls the list of operations. It is
       excluded from show_all and stays hidden until
       update_vscrollbar_visibility() shows it: while it is hidden the
       window keeps the exact width of the contents, and when it is
       shown the window grows by the width of the scrollbar, which
       then never covers the list nor the cancel buttons. */
    progress_vscrollbar = ctk_scrollbar_new (CTK_ORIENTATION_VERTICAL,
                                             ctk_scrolled_window_get_vadjustment (CTK_SCROLLED_WINDOW (scrolled)));
    ctk_widget_set_no_show_all (progress_vscrollbar, TRUE);
    ctk_widget_hide (progress_vscrollbar);

    /* The themes of the desktop draw a border on the scrolled window
       node itself, whether its shadow type is none or not, so the
       frame of the list would stay visible even while there is
       nothing to scroll, and the external scrollbar would grow
       without the top, bottom and right lines of the frame that a
       scrollbar gets while it lives inside the scrolled window.
       This provider removes those borders while the
       scrollbar is hidden and restores them while it is shown, so
       that the frame is only visible while there is something to
       scroll. While the frame is visible, the scrolled window also
       gets ten pixels of inner horizontal padding, the same border
       width that the window uses around everything else, so that
       the contents do not touch the frame lines; while it is hidden
       the padding is forced to zero, so that the frame always
       changes the geometry of the list and of the window together
       with its own visibility. While the frame is visible, the
       right border of the scrolled window is left out, because the
       frame of the external scrollbar already draws the line that
       separates the list from the scrollbar, and drawing also the
       right border of the scrolled window right next to it would
       draw the line doubled. The border-right-width sub-property is
       used rather than the border-right shorthand, which ctk does
       not apply to the right side alone. */
    provider = ctk_css_provider_new ();
    ctk_css_provider_load_from_data (provider,
                                     "scrolledwindow.progress-noframe"
                                     " { border-width: 0px; border-radius: 0px;"
                                     " padding: 0px; }\n"
                                     "scrolledwindow.progress-framed"
                                     " { padding: 0px 10px;"
                                     " border-right-width: 0px; }\n"
                                     "scrollbar.progress-noframe { border-width: 0px; }\n"
                                     "scrollbar.progress-framed { border-width: 1px; }\n",
                                     -1, NULL);
    ctk_style_context_add_provider (ctk_widget_get_style_context (scrolled),
                                    CTK_STYLE_PROVIDER (provider),
                                    CTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    ctk_style_context_add_provider (ctk_widget_get_style_context (progress_vscrollbar),
                                    CTK_STYLE_PROVIDER (provider),
                                    CTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref (provider);
    ctk_style_context_add_class (ctk_widget_get_style_context (scrolled),
                                 "progress-noframe");
    ctk_style_context_add_class (ctk_widget_get_style_context (progress_vscrollbar),
                                 "progress-noframe");

    hbox = ctk_box_new (CTK_ORIENTATION_HORIZONTAL, 0);
    ctk_box_pack_start (CTK_BOX (hbox),
                        scrolled,
                        TRUE, TRUE, 0);
    ctk_box_pack_start (CTK_BOX (hbox),
                        progress_vscrollbar,
                        FALSE, TRUE, 0);

    ctk_container_add (CTK_CONTAINER (progress_window),
                       hbox);
    progress_scrolled = scrolled;

    ctk_widget_show_all (progress_window);

    g_signal_connect (progress_window,
                      "delete_event",
                      (GCallback)delete_event, NULL);

    g_signal_connect (progress_window,
                      "size-allocate",
                      (GCallback)progress_window_size_allocate, NULL);

    status_icon = ctk_status_icon_new_from_icon_name ("system-file-manager");
    g_signal_connect (status_icon, "activate",
                      (GCallback)status_icon_activate_cb,
                      progress_window);

    ctk_status_icon_set_visible (status_icon, FALSE);

    return progress_window;
}

typedef struct
{
    CtkWidget *widget;
    BaulProgressInfo *info;
    CtkLabel *status;
    CtkLabel *details;
    CtkProgressBar *progress_bar;
} ProgressWidgetData;

static void
progress_widget_data_free (ProgressWidgetData *data)
{
    g_object_unref (data->info);
    g_free (data);
}

static void
update_data (ProgressWidgetData *data)
{
    char *status, *details;
    char *markup;

    status = baul_progress_info_get_status (data->info);
    ctk_label_set_text (data->status, status);
    g_free (status);

    details = baul_progress_info_get_details (data->info);
    markup = g_markup_printf_escaped ("<span size='small'>%s</span>", details);
    ctk_label_set_markup (data->details, markup);
    g_free (details);
    g_free (markup);
}

static void
update_progress (ProgressWidgetData *data)
{
    double progress;

    progress = baul_progress_info_get_progress (data->info);
    if (progress < 0)
    {
        ctk_progress_bar_pulse (data->progress_bar);
    }
    else
    {
        ctk_progress_bar_set_fraction (data->progress_bar, progress);
    }
}

static void
update_status_icon_and_window (void)
{
    char *tooltip;
    gboolean toshow;
    static gboolean window_shown = FALSE;

    tooltip = g_strdup_printf (ngettext ("%'d file operation active",
                                         "%'d file operations active",
                                         n_progress_ops),
                               n_progress_ops);

    ctk_status_icon_set_tooltip_text (status_icon, tooltip);
    g_free (tooltip);

    toshow = (n_progress_ops > 0);

    if (!toshow)
    {
        ctk_status_icon_set_visible (status_icon, FALSE);

        if (window_shown)
        {
            if (g_settings_get_boolean (baul_preferences, BAUL_PREFERENCES_SHOW_NOTIFICATIONS) &&
                !ctk_window_is_active (CTK_WINDOW (get_progress_window ())))
            {
                NotifyNotification *notification;

                notification = notify_notification_new ("baul",
                                                        _("Process completed"),
                                                        "system-file-manager");

                notify_notification_show (notification, NULL);

                g_object_unref (notification);
            }

            ctk_widget_hide (get_progress_window ());
            window_shown = FALSE;
        }
    }
    else if (toshow && !window_shown)
    {
        ctk_widget_show_all (get_progress_window ());
        ctk_status_icon_set_visible (status_icon, TRUE);
        ctk_window_present (CTK_WINDOW (get_progress_window ()));
        window_shown = TRUE;
    }
}

/* Show the external vertical scrollbar only while the natural height
   of the list of operations, for the width it currently has, does
   not fit in 85% of the height of the primary monitor; hide it
   otherwise, so that its column is only reserved while there is
   something to scroll. The width of the list does not depend on the
   visibility of the scrollbar, so measuring with the current
   allocation is stable across show and hide. Showing and hiding the
   scrollbar also shows and hides the frame of the list and of the
   scrollbar itself, together with the inner horizontal padding of
   the list, with the style provider of get_progress_window(). */
static void
update_vscrollbar_visibility (void)
{
    CtkWidget *window;
    CtkAllocation allocation;
    gint width, natural, max_height;

    window = get_progress_window ();

    ctk_widget_get_allocation (progress_box, &allocation);
    if (allocation.width > 1)
    {
        width = allocation.width;
    }
    else
    {
        ctk_widget_get_preferred_width (progress_box, NULL, &width);
    }

    max_height = get_max_height (window);

    ctk_widget_get_preferred_height_for_width (progress_box, width, NULL, &natural);

    if (natural > max_height)
    {
        ctk_style_context_remove_class (ctk_widget_get_style_context (progress_scrolled),
                                        "progress-noframe");
        ctk_style_context_add_class (ctk_widget_get_style_context (progress_scrolled),
                                     "progress-framed");
        ctk_style_context_remove_class (ctk_widget_get_style_context (progress_vscrollbar),
                                        "progress-noframe");
        ctk_style_context_add_class (ctk_widget_get_style_context (progress_vscrollbar),
                                     "progress-framed");
        ctk_widget_show (progress_vscrollbar);
    }
    else
    {
        ctk_widget_hide (progress_vscrollbar);
        ctk_style_context_remove_class (ctk_widget_get_style_context (progress_scrolled),
                                        "progress-framed");
        ctk_style_context_add_class (ctk_widget_get_style_context (progress_scrolled),
                                     "progress-noframe");
        ctk_style_context_add_class (ctk_widget_get_style_context (progress_vscrollbar),
                                     "progress-noframe");
        ctk_style_context_remove_class (ctk_widget_get_style_context (progress_vscrollbar),
                                        "progress-framed");
    }
}

static void
op_finished (ProgressWidgetData *data)
{
    ctk_widget_destroy (data->widget);

    update_vscrollbar_visibility ();

    n_progress_ops--;
    update_status_icon_and_window ();
}

static void
cancel_clicked (CtkWidget *button,
                ProgressWidgetData *data)
{
    baul_progress_info_cancel (data->info);
    ctk_widget_set_sensitive (button, FALSE);
}

static CtkWidget *
progress_widget_new (BaulProgressInfo *info)
{
    ProgressWidgetData *data;
    CtkWidget *label, *progress_bar, *hbox, *vbox, *box, *button, *image;

    data = g_new0 (ProgressWidgetData, 1);
    data->info = g_object_ref (info);

    vbox = ctk_box_new (CTK_ORIENTATION_VERTICAL, 0);
    ctk_box_set_spacing (CTK_BOX (vbox), 5);


    data->widget = vbox;
    g_object_set_data_full (G_OBJECT (data->widget),
                            "data", data,
                            (GDestroyNotify)progress_widget_data_free);

    label = ctk_label_new ("status");
    ctk_widget_set_size_request (label, 500, -1);
    ctk_label_set_line_wrap (CTK_LABEL (label), TRUE);
    ctk_label_set_line_wrap_mode (CTK_LABEL (label), PANGO_WRAP_WORD_CHAR);
    ctk_label_set_xalign (CTK_LABEL (label), 0.0);
    ctk_box_pack_start (CTK_BOX (vbox),
                        label,
                        TRUE, FALSE,
                        0);
    data->status = CTK_LABEL (label);

    hbox = ctk_box_new (CTK_ORIENTATION_HORIZONTAL, 10);

    progress_bar = ctk_progress_bar_new ();
    data->progress_bar = CTK_PROGRESS_BAR (progress_bar);
    ctk_progress_bar_set_pulse_step (data->progress_bar, 0.05);
    box = ctk_box_new (CTK_ORIENTATION_VERTICAL, 0);
    ctk_box_pack_start (CTK_BOX (box),
                       progress_bar,
                       TRUE,FALSE,
                       0);
    ctk_box_pack_start (CTK_BOX (hbox),
                       box,
                       TRUE,TRUE,
                       0);

    image = ctk_image_new_from_icon_name ("process-stop",
                                          CTK_ICON_SIZE_BUTTON);
    button = ctk_button_new ();
    ctk_container_add (CTK_CONTAINER (button), image);
    atk_object_set_name (ctk_widget_get_accessible (button), _("Cancel"));
    ctk_widget_set_tooltip_text (button, _("Cancel"));
    ctk_box_pack_start (CTK_BOX (hbox),
                        button,
                        FALSE,FALSE,
                        0);
    g_signal_connect (button, "clicked", (GCallback)cancel_clicked, data);

    ctk_box_pack_start (CTK_BOX (vbox),
                        hbox,
                        FALSE,FALSE,
                        0);

    label = ctk_label_new ("details");
    ctk_label_set_xalign (CTK_LABEL (label), 0.0);
    ctk_label_set_line_wrap (CTK_LABEL (label), TRUE);
    ctk_box_pack_start (CTK_BOX (vbox),
                        label,
                        TRUE, FALSE,
                        0);
    data->details = CTK_LABEL (label);

    ctk_widget_show_all (data->widget);

    update_data (data);
    update_progress (data);

    g_signal_connect_swapped (data->info,
                              "changed",
                              (GCallback)update_data, data);
    g_signal_connect_swapped (data->info,
                              "progress_changed",
                              (GCallback)update_progress, data);
    g_signal_connect_swapped (data->info,
                              "finished",
                              (GCallback)op_finished, data);

    return data->widget;
}

/* Scroll the operations list to the bottom, so that the operation
   that has just been added is visible right away, even when the list
   does not fit on the screen. The idle runs with a low priority,
   after the widgets have been allocated and the adjustment knows
   the final size, which is also when the visibility of the external
   scrollbar is refreshed with the final height of the list. */
static gboolean
scroll_to_bottom_idle (gpointer user_data)
{
    CtkScrolledWindow *scrolled = user_data;
    CtkAdjustment *adjustment;

    update_vscrollbar_visibility ();

    adjustment = ctk_scrolled_window_get_vadjustment (scrolled);
    ctk_adjustment_set_value (adjustment,
                              ctk_adjustment_get_upper (adjustment) -
                              ctk_adjustment_get_page_size (adjustment));

    return FALSE;
}

static void
handle_new_progress_info (BaulProgressInfo *info)
{
    CtkWidget *window, *progress;

    window = get_progress_window ();

    progress = progress_widget_new (info);
    ctk_box_pack_start (CTK_BOX (progress_box),
                        progress,
                        FALSE, FALSE, 6);

    update_vscrollbar_visibility ();

    g_idle_add_full (G_PRIORITY_LOW,
                     scroll_to_bottom_idle,
                     progress_scrolled,
                     NULL);

    ctk_window_present (CTK_WINDOW (window));

    n_progress_ops++;
    update_status_icon_and_window ();
}

static gboolean
new_op_started_timeout (BaulProgressInfo *info)
{
    if (baul_progress_info_get_is_paused (info))
    {
        return TRUE;
    }
    if (!baul_progress_info_get_is_finished (info))
    {
        handle_new_progress_info (info);
    }
    g_object_unref (info);
    return FALSE;
}

static void
new_op_started (BaulProgressInfo *info)
{
    g_signal_handlers_disconnect_by_func (info, (GCallback)new_op_started, NULL);
    g_timeout_add_seconds (2,
                           (GSourceFunc)new_op_started_timeout,
                           g_object_ref (info));
}

static void
baul_progress_info_init (BaulProgressInfo *info)
{
    info->cancellable = g_cancellable_new ();

    G_LOCK (progress_info);
    active_progress_infos = g_list_append (active_progress_infos, info);
    G_UNLOCK (progress_info);

    g_signal_connect (info, "started", (GCallback)new_op_started, NULL);
}

BaulProgressInfo *
baul_progress_info_new (void)
{
    BaulProgressInfo *info;

    info = g_object_new (BAUL_TYPE_PROGRESS_INFO, NULL);

    return info;
}

char *
baul_progress_info_get_status (BaulProgressInfo *info)
{
    char *res;

    G_LOCK (progress_info);

    if (info->status)
    {
        res = g_strdup (info->status);
    }
    else
    {
        res = g_strdup (_("Preparing"));
    }

    G_UNLOCK (progress_info);

    return res;
}

char *
baul_progress_info_get_details (BaulProgressInfo *info)
{
    char *res;

    G_LOCK (progress_info);

    if (info->details)
    {
        res = g_strdup (info->details);
    }
    else
    {
        res = g_strdup (_("Preparing"));
    }

    G_UNLOCK (progress_info);

    return res;
}

double
baul_progress_info_get_progress (BaulProgressInfo *info)
{
    double res;

    G_LOCK (progress_info);

    if (info->activity_mode)
    {
        res = -1.0;
    }
    else
    {
        res = info->progress;
    }

    G_UNLOCK (progress_info);

    return res;
}

void
baul_progress_info_cancel (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    g_cancellable_cancel (info->cancellable);

    G_UNLOCK (progress_info);
}

GCancellable *
baul_progress_info_get_cancellable (BaulProgressInfo *info)
{
    GCancellable *c;

    G_LOCK (progress_info);

    c = g_object_ref (info->cancellable);

    G_UNLOCK (progress_info);

    return c;
}

gboolean
baul_progress_info_get_is_started (BaulProgressInfo *info)
{
    gboolean res;

    G_LOCK (progress_info);

    res = info->started;

    G_UNLOCK (progress_info);

    return res;
}

gboolean
baul_progress_info_get_is_finished (BaulProgressInfo *info)
{
    gboolean res;

    G_LOCK (progress_info);

    res = info->finished;

    G_UNLOCK (progress_info);

    return res;
}

gboolean
baul_progress_info_get_is_paused (BaulProgressInfo *info)
{
    gboolean res;

    G_LOCK (progress_info);

    res = info->paused;

    G_UNLOCK (progress_info);

    return res;
}

static gboolean
idle_callback (gpointer data)
{
    BaulProgressInfo *info = data;
    gboolean start_at_idle;
    gboolean finish_at_idle;
    gboolean changed_at_idle;
    gboolean progress_at_idle;
    GSource *source;

    source = g_main_current_source ();

    G_LOCK (progress_info);

    /* Protect agains races where the source has
       been destroyed on another thread while it
       was being dispatched.
       Similar to what cdk_threads_add_idle does.
    */
    if (g_source_is_destroyed (source))
    {
        G_UNLOCK (progress_info);
        return FALSE;
    }

    /* We hadn't destroyed the source, so take a ref.
     * This might ressurect the object from dispose, but
     * that should be ok.
     */
    g_object_ref (info);

    g_assert (source == info->idle_source);

    g_source_unref (source);
    info->idle_source = NULL;

    start_at_idle = info->start_at_idle;
    finish_at_idle = info->finish_at_idle;
    changed_at_idle = info->changed_at_idle;
    progress_at_idle = info->progress_at_idle;

    info->start_at_idle = FALSE;
    info->finish_at_idle = FALSE;
    info->changed_at_idle = FALSE;
    info->progress_at_idle = FALSE;

    G_UNLOCK (progress_info);

    if (start_at_idle)
    {
        g_signal_emit (info,
                       signals[STARTED],
                       0);
    }

    if (changed_at_idle)
    {
        g_signal_emit (info,
                       signals[CHANGED],
                       0);
    }

    if (progress_at_idle)
    {
        g_signal_emit (info,
                       signals[PROGRESS_CHANGED],
                       0);
    }

    if (finish_at_idle)
    {
        g_signal_emit (info,
                       signals[FINISHED],
                       0);
    }

    g_object_unref (info);

    return FALSE;
}

/* Called with lock held */
static void
queue_idle (BaulProgressInfo *info, gboolean now)
{
    if (info->idle_source == NULL ||
            (now && !info->source_is_now))
    {
        if (info->idle_source)
        {
            g_source_destroy (info->idle_source);
            g_source_unref (info->idle_source);
            info->idle_source = NULL;
        }

        info->source_is_now = now;
        if (now)
        {
            info->idle_source = g_idle_source_new ();
        }
        else
        {
            info->idle_source = g_timeout_source_new (SIGNAL_DELAY_MSEC);
        }
        g_source_set_callback (info->idle_source, idle_callback, info, NULL);
        g_source_attach (info->idle_source, NULL);
    }
}

void
baul_progress_info_pause (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    if (!info->paused)
    {
        info->paused = TRUE;
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_resume (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    if (info->paused)
    {
        info->paused = FALSE;
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_start (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    if (!info->started)
    {
        info->started = TRUE;

        info->start_at_idle = TRUE;
        queue_idle (info, TRUE);
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_finish (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    if (!info->finished)
    {
        info->finished = TRUE;

        info->finish_at_idle = TRUE;
        queue_idle (info, TRUE);
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_take_status (BaulProgressInfo *info,
                                char *status)
{
    G_LOCK (progress_info);

    if (g_strcmp0 (info->status, status) != 0)
    {
        g_free (info->status);
        info->status = status;

        info->changed_at_idle = TRUE;
        queue_idle (info, FALSE);
    }
    else
    {
        g_free (status);
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_set_status (BaulProgressInfo *info,
                               const char *status)
{
    G_LOCK (progress_info);

    if (g_strcmp0 (info->status, status) != 0)
    {
        g_free (info->status);
        info->status = g_strdup (status);

        info->changed_at_idle = TRUE;
        queue_idle (info, FALSE);
    }

    G_UNLOCK (progress_info);
}


void
baul_progress_info_take_details (BaulProgressInfo *info,
                                 char           *details)
{
    G_LOCK (progress_info);

    if (g_strcmp0 (info->details, details) != 0)
    {
        g_free (info->details);
        info->details = details;

        info->changed_at_idle = TRUE;
        queue_idle (info, FALSE);
    }
    else
    {
        g_free (details);
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_set_details (BaulProgressInfo *info,
                                const char           *details)
{
    G_LOCK (progress_info);

    if (g_strcmp0 (info->details, details) != 0)
    {
        g_free (info->details);
        info->details = g_strdup (details);

        info->changed_at_idle = TRUE;
        queue_idle (info, FALSE);
    }

    G_UNLOCK (progress_info);
}

void
baul_progress_info_pulse_progress (BaulProgressInfo *info)
{
    G_LOCK (progress_info);

    info->activity_mode = TRUE;
    info->progress = 0.0;
    info->progress_at_idle = TRUE;
    queue_idle (info, FALSE);

    G_UNLOCK (progress_info);
}

void
baul_progress_info_set_progress (BaulProgressInfo *info,
                                 double                current,
                                 double                total)
{
    double current_percent;

    if (total <= 0)
    {
        current_percent = 1.0;
    }
    else
    {
        current_percent = current / total;

        if (current_percent < 0)
        {
            current_percent = 0;
        }

        if (current_percent > 1.0)
        {
            current_percent = 1.0;
        }
    }

    G_LOCK (progress_info);

    if (info->activity_mode || /* emit on switch from activity mode */
            fabs (current_percent - info->progress) > 0.005 /* Emit on change of 0.5 percent */
       )
    {
        info->activity_mode = FALSE;
        info->progress = current_percent;
        info->progress_at_idle = TRUE;
        queue_idle (info, FALSE);
    }

    G_UNLOCK (progress_info);
}
