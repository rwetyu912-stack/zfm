#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <gdk/gdkkeysyms.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ */
/* Callbacks implemented in Zig (core logic + filesystem orchestration) */
/* ------------------------------------------------------------------ */
extern void zig_start(void);
extern void zig_navigate_requested(const char *path);
extern void zig_cancel_path_edit(void);
extern void zig_back(void);
extern void zig_forward(void);
extern void zig_up(void);
extern void zig_home(void);
extern void zig_refresh(void);
extern void zig_hidden_toggled(int active);
extern void zig_filter_changed(const char *text);
extern void zig_place_clicked(int idx);
extern void zig_row_activated(int idx);
extern void zig_selection_changed(int idx);
extern void zig_activate_selected(void);
extern void zig_new_folder(void);
extern void zig_new_file(void);
extern void zig_rename(void);
extern void zig_copy(void);
extern void zig_cut(void);
extern void zig_paste(void);
extern void zig_trash(void);
extern void zig_terminal(void);
extern int zig_prompt_ok(const char *text);
extern void zig_prompt_cancel(void);

/* ------------------------------------------------------------------ */
/* Filesystem / process helpers exposed to Zig                        */
/* ------------------------------------------------------------------ */
typedef struct {
    int is_dir;
    int is_file;
    int is_link;
    long long size;
    long long mtime;
} FsInfo;

void *fs_opendir(const char *path) {
    return (void *)opendir(path);
}

const char *fs_readdir(void *handle) {
    DIR *dir = (DIR *)handle;
    if (!dir) return NULL;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
            continue;
        return ent->d_name;
    }
    return NULL;
}

void fs_closedir(void *handle) {
    DIR *dir = (DIR *)handle;
    if (dir) closedir(dir);
}

int fs_stat_info(const char *path, FsInfo *out) {
    if (!path || !out) return -1;
    struct stat lst;
    if (lstat(path, &lst) != 0) return -1;
    struct stat st = lst;
    int is_link = S_ISLNK(lst.st_mode) ? 1 : 0;
    if (is_link && stat(path, &st) != 0) st = lst;
    out->is_link = is_link;
    out->is_dir = S_ISDIR(st.st_mode) ? 1 : 0;
    out->is_file = S_ISREG(st.st_mode) ? 1 : 0;
    out->size = (long long)st.st_size;
    out->mtime = (long long)st.st_mtime;
    return 0;
}

int fs_realpath(const char *path, char *out, size_t cap) {
    if (!path || !out || cap == 0) return -1;
    char *resolved = realpath(path, NULL);
    if (!resolved) return -1;
    size_t len = strlen(resolved);
    if (len + 1 > cap) {
        free(resolved);
        return -1;
    }
    memcpy(out, resolved, len + 1);
    free(resolved);
    return 0;
}

int fs_exists(const char *path) {
    struct stat st;
    return (path && lstat(path, &st) == 0) ? 1 : 0;
}

int fs_is_text(const char *path) {
    if (!path) return 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    unsigned char buf[1024];
    size_t n = fread(buf, 1, sizeof(buf), f);
    fclose(f);
    if (n == 0) return 1;
    return memchr(buf, 0, n) == NULL ? 1 : 0;
}

int fs_getcwd(char *out, size_t cap) {
    if (!out || cap == 0) return -1;
    return getcwd(out, cap) ? 0 : -1;
}

const char *fs_home(void) {
    const char *home = getenv("HOME");
    return (home && home[0]) ? home : "/";
}

int fs_mkdir(const char *path) {
    if (!path) return -1;
    return mkdir(path, 0755) == 0 ? 0 : -1;
}

int fs_create_file(const char *path) {
    if (!path) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) return -1;
    close(fd);
    return 0;
}

int fs_rename_path(const char *old_path, const char *new_path) {
    if (!old_path || !new_path) return -1;
    return rename(old_path, new_path) == 0 ? 0 : -1;
}

int fs_trash(const char *path) {
    if (!path) return -1;
    GFile *file = g_file_new_for_path(path);
    GError *err = NULL;
    gboolean ok = g_file_trash(file, NULL, &err);
    if (!ok && err) {
        g_printerr("zfm: trash: %s\n", err->message);
        g_error_free(err);
    }
    g_object_unref(file);
    return ok ? 0 : -1;
}

int fs_spawn_detached(const char *const *argv) {
    if (!argv) return -1;
    GError *err = NULL;
    gboolean ok = g_spawn_async(NULL, (gchar **)argv, NULL,
                                G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &err);
    if (!ok) {
        if (err) {
            g_printerr("zfm: spawn: %s\n", err->message);
            g_error_free(err);
        }
        return -1;
    }
    return 0;
}

int fs_spawn_wait(const char *const *argv) {
    if (!argv) return -1;
    GError *err = NULL;
    gint status = 0;
    gboolean ok = g_spawn_sync(NULL, (gchar **)argv, NULL,
                               G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL,
                               &status, &err);
    if (!ok) {
        if (err) {
            g_printerr("zfm: spawn: %s\n", err->message);
            g_error_free(err);
        }
        return -1;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) return -1;
    return 0;
}

void fs_format_time(long long mtime, char *out, size_t cap) {
    if (!out || cap == 0) return;
    time_t t = (time_t)mtime;
    struct tm tmv;
    if (cap < 2 || localtime_r(&t, &tmv) == NULL) {
        out[0] = '-';
        if (cap > 1) out[1] = 0;
        return;
    }
    if (strftime(out, cap, "%Y-%m-%d %H:%M", &tmv) == 0) {
        out[0] = '-';
        out[1] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* GTK UI                                                             */
/* ------------------------------------------------------------------ */
static GtkApplication *app = NULL;
static GtkWidget *window = NULL;
static GtkWidget *list_box = NULL;
static GtkWidget *sidebar = NULL;
static GtkWidget *path_entry = NULL;
static GtkWidget *search_entry = NULL;
static GtkWidget *status_label = NULL;
static GtkWidget *hidden_btn = NULL;
static GtkWidget *btn_back = NULL;
static GtkWidget *btn_forward = NULL;
static GtkWidget *btn_up = NULL;
static GtkWidget *prompt_window = NULL;
static GtkWidget *prompt_entry = NULL;

static const char *css =
    /* Base */
    "window { background-color: #14151F; color: #CDD6F4; }\n"
    "headerbar { background-color: #171826; background-image: none;"
    " border-bottom: 1px solid #2A2C40; box-shadow: none;"
    " min-height: 32px; padding: 0 6px; }\n"
    "headerbar entry { padding: 2px 8px; border-radius: 7px; min-height: 0; }\n"
    "headerbar button { padding: 2px 6px; border-radius: 7px; min-height: 0; }\n"
    "headerbar button.image-button { padding: 2px; min-width: 26px; min-height: 26px; }\n"
    /* Entries */
    "entry { background: #1D1F2E; background-image: none; color: #CDD6F4;"
    " border: 1px solid #2A2C40; border-radius: 8px; box-shadow: none;"
    " padding: 5px 10px; }\n"
    "entry:focus { background: #1D2033; border-color: #E8C07D; }\n"
    "entry image { color: #8B93B0; }\n"
    /* Buttons: flat, rounded, gold accent on hover */
    "button { background: transparent; background-image: none; color: #CDD6F4;"
    " border: none; border-radius: 8px; box-shadow: none; text-shadow: none;"
    " padding: 5px 10px; }\n"
    "button:hover { background: #262A3F; background-image: none; color: #E8C07D; }\n"
    "button:active { background: #2B3350; background-image: none; color: #A0CAFD; }\n"
    "button:checked { background: #2B3350; background-image: none; color: #E8C07D; }\n"
    "button:disabled { background: transparent; background-image: none;"
    " color: #5A6994; }\n"
    "button.suggested-action { background: #E8C07D; background-image: none;"
    " color: #14151F; }\n"
    "button.suggested-action:hover { background: #F0D2A0; background-image: none;"
    " color: #14151F; }\n"
    /* File list */
    "list { background-color: #14151F; color: #CDD6F4; padding: 4px 2px; }\n"
    "list > row { padding: 6px 12px; border-radius: 7px; margin: 0 6px; }\n"
    "list > row:hover { background-color: #20222F; }\n"
    "list > row:selected { background-color: rgba(232, 192, 125, 0.14);"
    " color: #E8C07D; }\n"
    "list > row:selected:hover { background-color: rgba(232, 192, 125, 0.19); }\n"
    "row:selected .dim-icon { color: #E8C07D; }\n"
    /* Sidebar */
    ".sidebar { background-color: #10111B; border-right: 1px solid #2A2C40; }\n"
    ".sidebar row { padding: 7px 12px; border-radius: 8px; margin: 1px 6px; }\n"
    ".sidebar row:hover { background-color: #1E2030; }\n"
    ".sidebar row:selected { background-color: rgba(232, 192, 125, 0.14);"
    " color: #E8C07D; }\n"
    /* Dimmed text */
    ".dim { color: #7E86A5; font-size: 12px; }\n"
    ".dim-icon { color: #8B93B0; }\n"
    ".status { color: #7E86A5; font-size: 12px; }\n"
    /* Bottom action bar */
    ".actionbar { padding: 2px 8px; border-top: 1px solid #2A2C40;"
    " background-color: #171826; }\n"
    ".actionbar button { padding: 2px 7px; border-radius: 6px;"
    " font-size: 12px; min-height: 0; }\n"
    ".actionbar .status { font-size: 11px; }\n"
    /* Prompt dialog */
    ".prompt-window { background-color: #14151F; }\n"
    ".prompt-card { background: #1D1F2E; border: 1px solid #2A2C40;"
    " border-radius: 12px; padding: 18px; }\n"
    /* Slim scrollbars */
    "scrollbar { background: transparent; }\n"
    "scrollbar slider { background: #2A2C40; border-radius: 4px;"
    " min-width: 6px; min-height: 20px; margin: 2px; }\n"
    "scrollbar slider:hover { background: #3D4059; }\n"
    /* Tooltip */
    "tooltip, tooltip.background { background-color: #1D1F2E;"
    " border-radius: 8px; }\n"
    "tooltip label { color: #CDD6F4; }\n"
    /* Paned separator */
    "paned > separator { background: transparent; min-width: 6px; }\n";

static void on_path_activate(GtkEntry *entry, gpointer data);
static void on_search_changed(GtkSearchEntry *entry, gpointer data);
static void on_hidden_toggled(GtkToggleButton *btn, gpointer data);
static void on_back_clicked(GtkButton *btn, gpointer data);
static void on_forward_clicked(GtkButton *btn, gpointer data);
static void on_up_clicked(GtkButton *btn, gpointer data);
static void on_home_clicked(GtkButton *btn, gpointer data);
static void on_refresh_clicked(GtkButton *btn, gpointer data);
static void on_new_folder_clicked(GtkButton *btn, gpointer data);
static void on_new_file_clicked(GtkButton *btn, gpointer data);
static void on_rename_clicked(GtkButton *btn, gpointer data);
static void on_copy_clicked(GtkButton *btn, gpointer data);
static void on_cut_clicked(GtkButton *btn, gpointer data);
static void on_paste_clicked(GtkButton *btn, gpointer data);
static void on_trash_clicked(GtkButton *btn, gpointer data);
static void on_terminal_clicked(GtkButton *btn, gpointer data);
static void on_place_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data);
static void on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data);
static void on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer data);
static gboolean on_key_pressed(GtkEventControllerKey *controller, guint keyval,
                               guint keycode, GdkModifierType state,
                               gpointer data);
static void on_prompt_activate(GtkEntry *entry, gpointer data);
static gboolean on_prompt_close_request(GtkWindow *win, gpointer data);
static gboolean on_prompt_key_pressed(GtkEventControllerKey *controller,
                                      guint keyval, guint keycode,
                                      GdkModifierType state, gpointer data);
static void on_prompt_cancel_clicked(GtkButton *btn, gpointer data);
static void on_prompt_ok_clicked(GtkButton *btn, gpointer data);

static GtkWidget *make_icon_button(const char *icon_name, const char *tooltip,
                                   GCallback cb) {
    GtkWidget *btn = gtk_button_new_from_icon_name(icon_name);
    if (tooltip) gtk_widget_set_tooltip_text(btn, tooltip);
    if (cb) g_signal_connect(btn, "clicked", cb, NULL);
    return btn;
}

static GtkWidget *make_text_button(const char *label, const char *tooltip,
                                   GCallback cb) {
    GtkWidget *btn = gtk_button_new_with_label(label);
    if (tooltip) gtk_widget_set_tooltip_text(btn, tooltip);
    if (cb) g_signal_connect(btn, "clicked", cb, NULL);
    return btn;
}

static GtkWidget *make_list_row(const char *icon_name, const char *text,
                                gboolean expand) {
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *img = gtk_image_new_from_icon_name(icon_name);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 18);
    gtk_widget_add_css_class(img, "dim-icon");
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    if (expand) gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(box), img);
    gtk_box_append(GTK_BOX(box), label);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    return row;
}

static gboolean on_prompt_close_request(GtkWindow *win, gpointer data) {
    (void)data;
    if (prompt_window == GTK_WIDGET(win) && prompt_window != NULL) {
        prompt_window = NULL;
        prompt_entry = NULL;
        zig_prompt_cancel();
    }
    return FALSE;
}

static void close_prompt_now(gboolean notify_cancel) {
    if (!prompt_window) return;
    GtkWidget *w = prompt_window;
    prompt_window = NULL;
    prompt_entry = NULL;
    if (notify_cancel) zig_prompt_cancel();
    gtk_window_destroy(GTK_WINDOW(w));
}

static void prompt_accept(void) {
    if (!prompt_window || !prompt_entry) return;
    const char *text = gtk_editable_get_text(GTK_EDITABLE(prompt_entry));
    char *copy = g_strdup(text ? text : "");
    int should_close = zig_prompt_ok(copy);
    g_free(copy);
    if (should_close) close_prompt_now(FALSE);
}

static void on_prompt_activate(GtkEntry *entry, gpointer data) {
    (void)entry;
    (void)data;
    prompt_accept();
}

static void on_prompt_ok_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    prompt_accept();
}

static void on_prompt_cancel_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    close_prompt_now(TRUE);
}

static gboolean on_prompt_key_pressed(GtkEventControllerKey *controller,
                                      guint keyval, guint keycode,
                                      GdkModifierType state, gpointer data) {
    (void)controller;
    (void)keycode;
    (void)state;
    (void)data;
    if (keyval == GDK_KEY_Escape) {
        close_prompt_now(TRUE);
        return TRUE;
    }
    return FALSE;
}

void ui_show_prompt(const char *title, const char *initial, const char *ok_label) {
    if (prompt_window) close_prompt_now(TRUE);

    prompt_window = gtk_window_new();
    gtk_window_set_title(GTK_WINDOW(prompt_window), title ? title : "zfm");
    gtk_window_set_transient_for(GTK_WINDOW(prompt_window), GTK_WINDOW(window));
    gtk_window_set_modal(GTK_WINDOW(prompt_window), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(prompt_window), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(prompt_window), 420, -1);
    gtk_widget_add_css_class(prompt_window, "prompt-window");
    g_signal_connect(prompt_window, "close-request",
                     G_CALLBACK(on_prompt_close_request), NULL);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(outer, 14);
    gtk_widget_set_margin_bottom(outer, 14);
    gtk_widget_set_margin_start(outer, 14);
    gtk_widget_set_margin_end(outer, 14);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(box, "prompt-card");

    GtkWidget *label = gtk_label_new(title ? title : "Nama");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    prompt_entry = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(prompt_entry), initial ? initial : "");
    g_signal_connect(prompt_entry, "activate", G_CALLBACK(on_prompt_activate), NULL);
    gtk_box_append(GTK_BOX(box), label);
    gtk_box_append(GTK_BOX(box), prompt_entry);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_halign(buttons, GTK_ALIGN_END);
    gtk_widget_set_hexpand(buttons, TRUE);
    GtkWidget *cancel = gtk_button_new_with_label("Batal");
    GtkWidget *ok = gtk_button_new_with_label(ok_label ? ok_label : "OK");
    gtk_widget_add_css_class(ok, "suggested-action");
    g_signal_connect(cancel, "clicked", G_CALLBACK(on_prompt_cancel_clicked), NULL);
    g_signal_connect(ok, "clicked", G_CALLBACK(on_prompt_ok_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), cancel);
    gtk_box_append(GTK_BOX(buttons), ok);
    gtk_box_append(GTK_BOX(box), buttons);

    gtk_box_append(GTK_BOX(outer), box);
    gtk_window_set_child(GTK_WINDOW(prompt_window), outer);

    GtkEventController *kc = gtk_event_controller_key_new();
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_prompt_key_pressed), NULL);
    gtk_widget_add_controller(prompt_window, kc);

    gtk_window_present(GTK_WINDOW(prompt_window));
    gtk_widget_grab_focus(prompt_entry);
    gtk_editable_select_region(GTK_EDITABLE(prompt_entry), 0, -1);
}

void ui_set_title(const char *title) {
    if (window && title) gtk_window_set_title(GTK_WINDOW(window), title);
}

void ui_set_path_text(const char *path) {
    if (path_entry && path) gtk_editable_set_text(GTK_EDITABLE(path_entry), path);
}

void ui_set_status(const char *text) {
    if (status_label) gtk_label_set_text(GTK_LABEL(status_label), text ? text : "");
}

void ui_set_nav_state(int can_back, int can_forward, int can_up) {
    if (btn_back) gtk_widget_set_sensitive(btn_back, can_back ? TRUE : FALSE);
    if (btn_forward) gtk_widget_set_sensitive(btn_forward, can_forward ? TRUE : FALSE);
    if (btn_up) gtk_widget_set_sensitive(btn_up, can_up ? TRUE : FALSE);
}

void ui_focus_path_entry(void) {
    if (!path_entry) return;
    gtk_widget_grab_focus(path_entry);
    gtk_editable_select_region(GTK_EDITABLE(path_entry), 0, -1);
}

void ui_focus_list(void) {
    if (list_box) gtk_widget_grab_focus(list_box);
}

void ui_toggle_hidden(void) {
    if (!hidden_btn) return;
    gboolean active = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(hidden_btn));
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(hidden_btn), !active);
}

void ui_clear_places(void) {
    if (sidebar) gtk_list_box_remove_all(GTK_LIST_BOX(sidebar));
}

void ui_add_place(const char *icon, const char *label) {
    if (!sidebar) return;
    GtkWidget *row = make_list_row(icon, label, FALSE);
    gtk_list_box_append(GTK_LIST_BOX(sidebar), row);
}

void ui_clear_list(void) {
    if (list_box) gtk_list_box_remove_all(GTK_LIST_BOX(list_box));
}

void ui_add_row(const char *icon, const char *name, const char *size_text,
                const char *mtime_text) {
    if (!list_box) return;
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);

    GtkWidget *img = gtk_image_new_from_icon_name(icon);
    gtk_image_set_pixel_size(GTK_IMAGE(img), 18);
    gtk_widget_add_css_class(img, "dim-icon");

    GtkWidget *name_label = gtk_label_new(name);
    gtk_label_set_xalign(GTK_LABEL(name_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(name_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand(name_label, TRUE);
    gtk_widget_set_tooltip_text(name_label, name);

    GtkWidget *size_label = gtk_label_new(size_text);
    gtk_widget_set_size_request(size_label, 90, -1);
    gtk_label_set_xalign(GTK_LABEL(size_label), 1.0f);
    gtk_widget_add_css_class(size_label, "dim");

    GtkWidget *mtime_label = gtk_label_new(mtime_text);
    gtk_widget_set_size_request(mtime_label, 140, -1);
    gtk_label_set_xalign(GTK_LABEL(mtime_label), 1.0f);
    gtk_widget_add_css_class(mtime_label, "dim");

    gtk_box_append(GTK_BOX(box), img);
    gtk_box_append(GTK_BOX(box), name_label);
    gtk_box_append(GTK_BOX(box), size_label);
    gtk_box_append(GTK_BOX(box), mtime_label);
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
    gtk_list_box_append(GTK_LIST_BOX(list_box), row);
}

static void on_path_activate(GtkEntry *entry, gpointer data) {
    (void)data;
    zig_navigate_requested(gtk_editable_get_text(GTK_EDITABLE(entry)));
}

static void on_search_changed(GtkSearchEntry *entry, gpointer data) {
    (void)data;
    zig_filter_changed(gtk_editable_get_text(GTK_EDITABLE(entry)));
}

static void on_hidden_toggled(GtkToggleButton *btn, gpointer data) {
    (void)data;
    zig_hidden_toggled(gtk_toggle_button_get_active(btn) ? 1 : 0);
}

static void on_back_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_back();
}
static void on_forward_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_forward();
}
static void on_up_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_up();
}
static void on_home_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_home();
}
static void on_refresh_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_refresh();
}
static void on_new_folder_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_new_folder();
}
static void on_new_file_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_new_file();
}
static void on_rename_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_rename();
}
static void on_copy_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_copy();
}
static void on_cut_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_cut();
}
static void on_paste_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_paste();
}
static void on_trash_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_trash();
}
static void on_terminal_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    (void)data;
    zig_terminal();
}

static void on_place_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    (void)data;
    if (!row) return;
    zig_place_clicked(gtk_list_box_row_get_index(row));
}

static void on_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    (void)data;
    if (!row) return;
    zig_row_activated(gtk_list_box_row_get_index(row));
}

static void on_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    (void)data;
    if (row) zig_selection_changed(gtk_list_box_row_get_index(row));
    else zig_selection_changed(-1);
}

static gboolean on_key_pressed(GtkEventControllerKey *controller, guint keyval,
                               guint keycode, GdkModifierType state,
                               gpointer data) {
    (void)controller;
    (void)keycode;
    (void)data;
    if (prompt_window) return FALSE;

    GtkWidget *focus = gtk_root_get_focus(GTK_ROOT(window));
    GdkModifierType mods = state & gtk_accelerator_get_default_mod_mask();
    gboolean ctrl = (mods & GDK_CONTROL_MASK) != 0;
    gboolean shift = (mods & GDK_SHIFT_MASK) != 0;
    gboolean alt = (mods & GDK_ALT_MASK) != 0;
    guint lower = gdk_keyval_to_lower(keyval);

    if (focus == path_entry) {
        if (keyval == GDK_KEY_Escape && mods == 0) {
            zig_cancel_path_edit();
            return TRUE;
        }
        if (ctrl && !alt && lower == GDK_KEY_l) {
            gtk_editable_select_region(GTK_EDITABLE(path_entry), 0, -1);
            return TRUE;
        }
        return FALSE;
    }
    if (focus == search_entry) {
        if (keyval == GDK_KEY_Escape && mods == 0) {
            if (strlen(gtk_editable_get_text(GTK_EDITABLE(search_entry))) > 0) {
                gtk_editable_set_text(GTK_EDITABLE(search_entry), "");
                return TRUE;
            }
            ui_focus_list();
            return TRUE;
        }
        if (ctrl && !alt && lower == GDK_KEY_l) {
            ui_focus_path_entry();
            return TRUE;
        }
        return FALSE;
    }

    if (ctrl && !alt) {
        if (!shift && lower == GDK_KEY_l) { ui_focus_path_entry(); return TRUE; }
        if (!shift && lower == GDK_KEY_h) { ui_toggle_hidden(); return TRUE; }
        if (!shift && lower == GDK_KEY_r) { zig_refresh(); return TRUE; }
        if (!shift && lower == GDK_KEY_c) { zig_copy(); return TRUE; }
        if (!shift && lower == GDK_KEY_x) { zig_cut(); return TRUE; }
        if (!shift && lower == GDK_KEY_v) { zig_paste(); return TRUE; }
        if (shift && lower == GDK_KEY_n) { zig_new_folder(); return TRUE; }
        if (!shift && lower == GDK_KEY_n) { zig_new_file(); return TRUE; }
        return FALSE;
    }

    if (alt && !ctrl) {
        if (keyval == GDK_KEY_Left) { zig_back(); return TRUE; }
        if (keyval == GDK_KEY_Right) { zig_forward(); return TRUE; }
        if (keyval == GDK_KEY_Up) { zig_up(); return TRUE; }
        return FALSE;
    }

    if (mods == 0) {
        if (keyval == GDK_KEY_F2) { zig_rename(); return TRUE; }
        if (keyval == GDK_KEY_Delete) { zig_trash(); return TRUE; }
        if (keyval == GDK_KEY_BackSpace) { zig_up(); return TRUE; }
        if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) {
            if (focus && (GTK_IS_BUTTON(focus) || focus == list_box)) return FALSE;
            zig_activate_selected();
            return TRUE;
        }
        if (keyval == GDK_KEY_Escape) {
            ui_focus_list();
            return TRUE;
        }
    }
    return FALSE;
}

static void on_activate(GtkApplication *application, gpointer user_data) {
    (void)user_data;

    GdkDisplay *display = gdk_display_get_default();
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, css);
    gtk_style_context_add_provider_for_display(
        display, GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);

    window = gtk_application_window_new(application);
    gtk_window_set_title(GTK_WINDOW(window), "zfm");
    gtk_window_set_default_size(GTK_WINDOW(window), 1100, 700);

    GtkWidget *header = gtk_header_bar_new();
    btn_back = make_icon_button("go-previous-symbolic", "Kembali (Alt+Left)",
                                G_CALLBACK(on_back_clicked));
    btn_forward = make_icon_button("go-next-symbolic", "Maju (Alt+Right)",
                                   G_CALLBACK(on_forward_clicked));
    btn_up = make_icon_button("go-up-symbolic", "Folder atas (Backspace)",
                              G_CALLBACK(on_up_clicked));
    GtkWidget *home_btn = make_icon_button("go-home-symbolic", "Home",
                                           G_CALLBACK(on_home_clicked));
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), btn_back);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), btn_forward);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), btn_up);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(header), home_btn);

    path_entry = gtk_entry_new();
    gtk_widget_set_hexpand(path_entry, TRUE);
    gtk_widget_set_size_request(path_entry, 420, -1);
    gtk_widget_set_tooltip_text(path_entry, "Path (Ctrl+L)");
    g_signal_connect(path_entry, "activate", G_CALLBACK(on_path_activate), NULL);
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(header), path_entry);

    search_entry = gtk_search_entry_new();
    gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(search_entry), "Cari...");
    gtk_search_entry_set_search_delay(GTK_SEARCH_ENTRY(search_entry), 0);
    gtk_widget_set_size_request(search_entry, 170, -1);
    g_signal_connect(search_entry, "changed",
                     G_CALLBACK(on_search_changed), NULL);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), search_entry);

    hidden_btn = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(hidden_btn), "view-reveal-symbolic");
    gtk_widget_set_tooltip_text(hidden_btn, "Tampilkan file tersembunyi (Ctrl+H)");
    g_signal_connect(hidden_btn, "toggled", G_CALLBACK(on_hidden_toggled), NULL);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), hidden_btn);

    GtkWidget *refresh_btn = make_icon_button("view-refresh-symbolic",
                                              "Refresh (Ctrl+R)",
                                              G_CALLBACK(on_refresh_clicked));
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), refresh_btn);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_child(GTK_WINDOW(window), root);

    GtkWidget *paned = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_vexpand(paned, TRUE);
    gtk_paned_set_position(GTK_PANED(paned), 190);
    gtk_paned_set_shrink_start_child(GTK_PANED(paned), FALSE);

    GtkWidget *side_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(side_scroll),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(side_scroll, 180, -1);
    sidebar = gtk_list_box_new();
    gtk_widget_add_css_class(sidebar, "sidebar");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(sidebar), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(sidebar), TRUE);
    g_signal_connect(sidebar, "row-activated",
                     G_CALLBACK(on_place_activated), NULL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(side_scroll), sidebar);
    gtk_paned_set_start_child(GTK_PANED(paned), side_scroll);

    GtkWidget *list_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(list_scroll),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    list_box = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list_box), GTK_SELECTION_SINGLE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list_box), FALSE);
    g_signal_connect(list_box, "row-activated",
                     G_CALLBACK(on_row_activated), NULL);
    g_signal_connect(list_box, "row-selected",
                     G_CALLBACK(on_row_selected), NULL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(list_scroll), list_box);
    gtk_paned_set_end_child(GTK_PANED(paned), list_scroll);
    gtk_box_append(GTK_BOX(root), paned);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(bar, "actionbar");
    gtk_box_append(GTK_BOX(bar), make_text_button("Folder+", "Folder baru (Ctrl+Shift+N)",
                                                  G_CALLBACK(on_new_folder_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("File+", "File baru (Ctrl+N)",
                                                  G_CALLBACK(on_new_file_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Rename", "Ganti nama (F2)",
                                                  G_CALLBACK(on_rename_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Copy", "Salin (Ctrl+C)",
                                                  G_CALLBACK(on_copy_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Cut", "Pindah (Ctrl+X)",
                                                  G_CALLBACK(on_cut_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Paste", "Tempel (Ctrl+V)",
                                                  G_CALLBACK(on_paste_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Trash", "Buang ke trash (Delete)",
                                                  G_CALLBACK(on_trash_clicked)));
    gtk_box_append(GTK_BOX(bar), make_text_button("Terminal", "Buka terminal di folder ini",
                                                  G_CALLBACK(on_terminal_clicked)));

    status_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(status_label), 1.0f);
    gtk_label_set_ellipsize(GTK_LABEL(status_label), PANGO_ELLIPSIZE_START);
    gtk_widget_set_hexpand(status_label, TRUE);
    gtk_widget_add_css_class(status_label, "status");
    gtk_box_append(GTK_BOX(bar), status_label);
    gtk_box_append(GTK_BOX(root), bar);

    GtkEventController *kc = gtk_event_controller_key_new();
    g_signal_connect(kc, "key-pressed", G_CALLBACK(on_key_pressed), NULL);
    gtk_widget_add_controller(window, kc);

    gtk_window_present(GTK_WINDOW(window));
    zig_start();
}

int ui_run(void) {
    app = gtk_application_new("id.topi.Zfm", G_APPLICATION_DEFAULT_FLAGS);
    if (!app) return 1;
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    int status = g_application_run(G_APPLICATION(app), 0, NULL);
    g_object_unref(app);
    app = NULL;
    return status;
}
