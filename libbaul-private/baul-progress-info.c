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

static CtkWidget *
get_progress_window (void)
{
    static CtkWidget *progress_window = NULL;
    CtkWidget *vbox;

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

    ctk_container_add (CTK_CONTAINER (progress_window),
                       vbox);

    ctk_widget_show_all (progress_window);

    g_signal_connect (progress_window,
                      "delete_event",
                      (GCallback)delete_event, NULL);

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

static void
op_finished (ProgressWidgetData *data)
{
    ctk_widget_destroy (data->widget);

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

static void
handle_new_progress_info (BaulProgressInfo *info)
{
    CtkWidget *window, *progress;

    window = get_progress_window ();

    progress = progress_widget_new (info);
    ctk_box_pack_start (CTK_BOX (ctk_bin_get_child (CTK_BIN (window))),
                        progress,
                        FALSE, FALSE, 6);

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
