/*
 * GS5 Control for Linux
 * Unofficial lighting controller for the Creative Sound Blaster GS5 (USB 041e:329d).
 * Protocol reverse-engineered from captures of USB traffic
 *
 * BUILD (needs GTK3 dev files: libgtk-3-dev / gtk3-devel):
 *   gcc -O2 -Wall -o gs5-control gs5-control.c $(pkg-config --cflags --libs gtk+-3.0)
 * Written as a GTK application by github.com/gzowski
 */

#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <glib-unix.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define FRAME_LEN   64
#define NUM_MODES   6
#define MAX_COLORS  7

typedef struct {
    const char *name;
    const char *blurb;
    int ncolors;
    gboolean has_speed;
    gboolean has_preset;
} ModeInfo;

static const ModeInfo MODES[NUM_MODES] = {
    { "Chaser",     "A light chases along the bar.",                 1, TRUE,  FALSE },
    { "Aurora",     "Built-in blue / green / purple aurora.",        0, TRUE,  FALSE },
    { "Peak Meter", "Reacts to the audio level.",                    5,
#ifdef GS5_PEAK_SPEED
                                                                        TRUE,
#else
                                                                        FALSE,
#endif
                                                                               FALSE },
    { "Glowing",    "Colours fade in and out.",                      7, TRUE,  TRUE  },
    { "Wave",       "Colours ripple across the bar.",                7, TRUE,  TRUE  },
    { "Cycle",      "Cycles through the colour wheel.",              0, TRUE,  FALSE },
};

/* animation period in ms for speed level 1 to 7 (smaller = faster) */
static const guint16 SPEED_MS[8] = { 0, 6000, 4000, 2500, 1333, 750, 375, 250 };

static const guint8 RAINBOW[MAX_COLORS][3] = {
    { 255, 0, 0 }, { 255, 127, 0 }, { 255, 255, 0 }, { 0, 255, 0 },
    { 0, 255, 255 }, { 0, 0, 255 }, { 143, 0, 255 },
};

enum { ST_DISCONNECTED, ST_CONNECTED, ST_NOACCESS };

typedef struct {
    GtkWidget *win, *status, *body;
    GtkWidget *sw_wide, *sw_light, *sc_bright, *combo_mode, *stack;
    GtkWidget *btn[NUM_MODES][MAX_COLORS];
    GtkWidget *speed[NUM_MODES];
    GtkWidget *preset[NUM_MODES];
    GdkRGBA    saved[NUM_MODES][MAX_COLORS];
    gboolean   have_saved[NUM_MODES];

    int      fd, state;
    char     path[64];
    guint    fdsrc, bright_timer;
    gboolean bright_dirty;
    int      syncing;
    gboolean debug;
} App;

/* Device detection */

static gboolean find_device(char *out, size_t n)
{
    const char *ov = g_getenv("GS5_HIDRAW");
    if (ov && *ov) {
        if (access(ov, F_OK) != 0) return FALSE;
        g_strlcpy(out, ov, n);
        return TRUE;
    }
    DIR *d = opendir("/sys/class/hidraw");
    if (!d) return FALSE;
    struct dirent *e;
    gboolean found = FALSE;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "hidraw", 6) != 0) continue;
        char link[300], real[PATH_MAX];
        snprintf(link, sizeof link, "/sys/class/hidraw/%s/device", e->d_name);
        if (!realpath(link, real)) continue;
        if (strcasestr(real, "041E:329D")) {
            g_snprintf(out, n, "/dev/%s", e->d_name);
            found = TRUE;
            break;
        }
    }
    closedir(d);
    return found;
}

static void dump(const char *tag, const guint8 *b, int n)
{
    fprintf(stderr, "%s", tag);
    for (int i = 0; i < n && i < 40; i++) fprintf(stderr, " %02x", b[i]);
    fprintf(stderr, "\n");
}

/* Frame: 05 6a <group> <len> 00 <payload...>, zero-padded to 64 bytes, one write(). */

static gboolean gs5_send(App *a, guint8 group, const guint8 *payload, guint8 n)
{
    if (a->fd < 0 || a->state != ST_CONNECTED) return FALSE;
    guint8 f[FRAME_LEN] = { 0x05, 0x6a, group, n, 0x00 };
    memcpy(f + 5, payload, n);
    if (a->debug) dump("TX", f, 5 + n);
    ssize_t w = write(a->fd, f, FRAME_LEN);
    if (w != FRAME_LEN) {
        g_printerr("write to %s failed: %s\n", a->path, g_strerror(errno));
        return FALSE;
    }
    return TRUE;
}

static guint8 to8(double v)
{
    int x = (int)(v * 255.0 + 0.5);
    return (guint8)(x < 0 ? 0 : x > 255 ? 255 : x);
}

static void send_mode(App *a, int slot)       { guint8 p[] = { 0x2d, (guint8)slot };            gs5_send(a, 0x3a, p, sizeof p); }
static void send_lighting(App *a, gboolean on){ guint8 p[] = { 0x25, on ? 1 : 0 };              gs5_send(a, 0x3a, p, sizeof p); }
static void send_superwide(App *a, gboolean on){ guint8 p[] = { 0x01, on ? 1 : 0 };             gs5_send(a, 0x4a, p, sizeof p); }
static void send_brightness(App *a, int pct)  { guint8 p[] = { 0x27, (guint8)(pct * 255 / 100) }; gs5_send(a, 0x3a, p, sizeof p); }

static void send_speed(App *a, int slot, int level)
{
    guint16 ms = SPEED_MS[level];
    guint8 p[] = { 0x2b, (guint8)slot, 0x03, (guint8)(ms & 0xff), (guint8)(ms >> 8) };
    gs5_send(a, 0x3a, p, sizeof p);
}

/* palette entry */
static void send_palette(App *a, int slot)
{
    int n = MODES[slot - 1].ncolors;
    guint8 p[4 + 4 * MAX_COLORS];
    int k = 0;
    p[k++] = 0x2b; p[k++] = (guint8)slot; p[k++] = 0x01; p[k++] = 0x01;
    for (int i = 0; i < n; i++) {
        GdkRGBA c;
        gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(a->btn[slot - 1][i]), &c);
        p[k++] = 0xff; p[k++] = to8(c.blue); p[k++] = to8(c.green); p[k++] = to8(c.red);
    }
    gs5_send(a, 0x3a, p, (guint8)k);
}

/* UI informational */

#define SYNC_BEGIN(a) ((a)->syncing++)
#define SYNC_END(a)   ((a)->syncing--)

static void set_status(App *a)
{
    GtkStyleContext *sc = gtk_widget_get_style_context(a->status);
    gtk_style_context_remove_class(sc, "status-ok");
    gtk_style_context_remove_class(sc, "status-bad");
    gtk_style_context_remove_class(sc, "status-warn");
    switch (a->state) {
    case ST_CONNECTED:
        gtk_label_set_text(GTK_LABEL(a->status), "Device: Connected");
        gtk_style_context_add_class(sc, "status-ok");
        break;
    case ST_NOACCESS:
        gtk_label_set_text(GTK_LABEL(a->status), "Device: Connected (no permission - see udev rule)");
        gtk_style_context_add_class(sc, "status-warn");
        break;
    default:
        gtk_label_set_text(GTK_LABEL(a->status), "Device: Disconnected");
        gtk_style_context_add_class(sc, "status-bad");
    }
    gtk_widget_set_sensitive(a->body, a->state == ST_CONNECTED);
}

static void show_mode_page(App *a, int slot)
{
    char name[8];
    if (slot >= 1 && slot <= NUM_MODES) snprintf(name, sizeof name, "m%d", slot);
    else snprintf(name, sizeof name, "none");
    gtk_stack_set_visible_child_name(GTK_STACK(a->stack), name);
}

static void set_buttons_enabled(App *a, int m, gboolean en)
{
    for (int i = 0; i < MODES[m].ncolors; i++) gtk_widget_set_sensitive(a->btn[m][i], en);
}

static void apply_rainbow_to_buttons(App *a, int m)
{
    for (int i = 0; i < MODES[m].ncolors; i++) {
        GdkRGBA c = { RAINBOW[i][0] / 255.0, RAINBOW[i][1] / 255.0, RAINBOW[i][2] / 255.0, 1.0 };
        gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(a->btn[m][i]), &c);
    }
}

static void save_custom(App *a, int m)
{
    for (int i = 0; i < MODES[m].ncolors; i++)
        gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(a->btn[m][i]), &a->saved[m][i]);
    a->have_saved[m] = TRUE;
}

/* UI to device */

static void on_mode_changed(GtkComboBox *cb, gpointer ud)
{
    App *a = ud;
    int idx = gtk_combo_box_get_active(cb);
    if (a->syncing || idx < 0) return;
    show_mode_page(a, idx + 1);
    send_mode(a, idx + 1);
}

static void on_wide(GObject *o, GParamSpec *p, gpointer ud)
{
    App *a = ud; (void)p;
    if (!a->syncing) send_superwide(a, gtk_switch_get_active(GTK_SWITCH(o)));
}

static void on_light(GObject *o, GParamSpec *p, gpointer ud)
{
    App *a = ud; (void)p;
    if (!a->syncing) send_lighting(a, gtk_switch_get_active(GTK_SWITCH(o)));
}

static gboolean bright_flush(gpointer ud)
{
    App *a = ud;
    if (a->bright_dirty) {
        a->bright_dirty = FALSE;
        send_brightness(a, (int)(gtk_range_get_value(GTK_RANGE(a->sc_bright)) + 0.5));
        return G_SOURCE_CONTINUE;
    }
    a->bright_timer = 0;
    return G_SOURCE_REMOVE;
}

static void on_bright(GtkRange *r, gpointer ud)
{
    App *a = ud; (void)r;
    if (a->syncing) return;
    a->bright_dirty = TRUE;
    if (!a->bright_timer) {
        bright_flush(a);
        a->bright_timer = g_timeout_add(70, bright_flush, a);
    }
}

static void on_speed(GtkRange *r, gpointer ud)
{
    App *a = ud;
    if (a->syncing) return;
    int slot = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(r), "slot"));
    send_speed(a, slot, (int)(gtk_range_get_value(r) + 0.5));
}

static void on_color(GtkColorButton *b, gpointer ud)
{
    App *a = ud;
    if (a->syncing) return;
    send_palette(a, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "slot")));
}

static void on_preset(GtkComboBox *cb, gpointer ud)
{
    App *a = ud;
    if (a->syncing) return;
    int slot = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(cb), "slot"));
    int m = slot - 1;
    if (gtk_combo_box_get_active(cb) == 0) {             /* Rainbow */
        save_custom(a, m);
        apply_rainbow_to_buttons(a, m);
        set_buttons_enabled(a, m, FALSE);
        send_palette(a, slot);
    } else {                                             /* Custom */
        if (a->have_saved[m])
            for (int i = 0; i < MODES[m].ncolors; i++)
                gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(a->btn[m][i]), &a->saved[m][i]);
        set_buttons_enabled(a, m, TRUE);
        send_palette(a, slot);
    }
}

/* Device to UI */

static void sync_palette(App *a, int slot, const guint8 *ent, int n)
{
    int m = slot - 1;
    if (m < 0 || m >= NUM_MODES || MODES[m].ncolors == 0) return;
    if (n > MODES[m].ncolors) n = MODES[m].ncolors;
    SYNC_BEGIN(a);
    gboolean rainbow = (n == MODES[m].ncolors);
    for (int i = 0; i < n; i++) {
        guint8 B = ent[i * 4 + 1], G = ent[i * 4 + 2], R = ent[i * 4 + 3];
        GdkRGBA c = { R / 255.0, G / 255.0, B / 255.0, 1.0 };
        gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(a->btn[m][i]), &c);
        if (R != RAINBOW[i][0] || G != RAINBOW[i][1] || B != RAINBOW[i][2]) rainbow = FALSE;
    }
    if (MODES[m].has_preset) {
        if (!rainbow) save_custom(a, m);
        gtk_combo_box_set_active(GTK_COMBO_BOX(a->preset[m]), rainbow ? 0 : 1);
        set_buttons_enabled(a, m, !rainbow);
    }
    SYNC_END(a);
}

static void sync_speed(App *a, int slot, guint16 ms)
{
    int m = slot - 1;
    if (m < 0 || m >= NUM_MODES || !a->speed[m]) return;
    int best = 1;
    for (int l = 1; l <= 7; l++)
        if (abs((int)SPEED_MS[l] - (int)ms) < abs((int)SPEED_MS[best] - (int)ms)) best = l;
    SYNC_BEGIN(a);
    gtk_range_set_value(GTK_RANGE(a->speed[m]), best);
    SYNC_END(a);
}

static void handle_frame(App *a, const guint8 *f, int n)
{
    if (a->debug) dump("RX", f, n);
    if (n < 6 || f[0] != 0x05 || f[1] != 0x6a) return;
    guint8 group = f[2];
    int len = f[3] | (f[4] << 8);
    const guint8 *p = f + 5;
    if (len < 1 || 5 + len > n) return;

    if (group == 0x4a && len >= 2 && p[0] == 0x00) {
        SYNC_BEGIN(a);
        gtk_switch_set_active(GTK_SWITCH(a->sw_wide), p[1] != 0);
        gtk_switch_set_state(GTK_SWITCH(a->sw_wide), p[1] != 0);
        SYNC_END(a);
        return;
    }
    if (group != 0x3a) return;

    switch (p[0]) {
    case 0x2e:
        if (len >= 2 && p[1] >= 1 && p[1] <= NUM_MODES) {
            SYNC_BEGIN(a);
            gtk_combo_box_set_active(GTK_COMBO_BOX(a->combo_mode), p[1] - 1);
            show_mode_page(a, p[1]);
            SYNC_END(a);
        }
        break;
    case 0x26:
        if (len >= 2) {
            SYNC_BEGIN(a);
            gtk_switch_set_active(GTK_SWITCH(a->sw_light), p[1] != 0);
            gtk_switch_set_state(GTK_SWITCH(a->sw_light), p[1] != 0);
            SYNC_END(a);
        }
        break;
    case 0x2c:
        if (len >= 4 && p[2] == 0x01) sync_palette(a, p[1], p + 4, (len - 4) / 4);
        else if (len >= 5 && p[2] == 0x03) sync_speed(a, p[1], (guint16)(p[3] | (p[4] << 8)));
        break;
    default: break;
    }
}

/* Connection */

static void disconnect(App *a)
{
    if (a->fdsrc) { g_source_remove(a->fdsrc); a->fdsrc = 0; }
    if (a->fd >= 0) { close(a->fd); a->fd = -1; }
    a->state = ST_DISCONNECTED;
    set_status(a);
}

static gboolean on_readable(gint fd, GIOCondition cond, gpointer ud)
{
    App *a = ud;
    guint8 buf[FRAME_LEN];
    if (cond & (G_IO_ERR | G_IO_HUP)) { a->fdsrc = 0; disconnect(a); return G_SOURCE_REMOVE; }
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0) {
            if (errno == EAGAIN || errno == EINTR) break;
            a->fdsrc = 0; disconnect(a); return G_SOURCE_REMOVE;
        }
        if (r == 0) break;
        handle_frame(a, buf, (int)r);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean poll_device(gpointer ud)
{
    App *a = ud;
    char p[64];
    if (!find_device(p, sizeof p)) {
        if (a->fd >= 0 || a->state != ST_DISCONNECTED) disconnect(a);
        return G_SOURCE_CONTINUE;
    }
    if (a->fd >= 0 && strcmp(p, a->path) == 0) return G_SOURCE_CONTINUE;
    if (a->fd >= 0) disconnect(a);

    g_strlcpy(a->path, p, sizeof a->path);
    int fd = open(p, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        int st = (errno == EACCES || errno == EPERM) ? ST_NOACCESS : ST_DISCONNECTED;
        if (a->state != st) { a->state = st; set_status(a); }
        return G_SOURCE_CONTINUE;
    }
    a->fd = fd;
    a->state = ST_CONNECTED;
    a->fdsrc = g_unix_fd_add(fd, G_IO_IN | G_IO_ERR | G_IO_HUP, on_readable, a);
    SYNC_BEGIN(a);
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->combo_mode), -1);
    show_mode_page(a, 0);
    SYNC_END(a);
    set_status(a);
    return G_SOURCE_CONTINUE;
}

/* UI */
static GtkWidget *label_with_class(const char *text, const char *cls)
{
    GtkWidget *l = gtk_label_new(text);
    gtk_widget_set_halign(l, GTK_ALIGN_START);
    if (cls) gtk_style_context_add_class(gtk_widget_get_style_context(l), cls);
    return l;
}

static GtkWidget *make_mode_page(App *a, int m)
{
    const ModeInfo *mi = &MODES[m];
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

    gtk_box_pack_start(GTK_BOX(box), label_with_class(mi->name, "mode-title"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), label_with_class(mi->blurb, "dim"), FALSE, FALSE, 0);

    if (mi->has_preset) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        gtk_box_pack_start(GTK_BOX(row), label_with_class("Palette", NULL), FALSE, FALSE, 0);
        GtkWidget *cb = gtk_combo_box_text_new();
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cb), "Rainbow");
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(cb), "Custom");
        gtk_combo_box_set_active(GTK_COMBO_BOX(cb), 1);
        g_object_set_data(G_OBJECT(cb), "slot", GINT_TO_POINTER(m + 1));
        g_signal_connect(cb, "changed", G_CALLBACK(on_preset), a);
        a->preset[m] = cb;
        gtk_box_pack_start(GTK_BOX(row), cb, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    }

    if (mi->ncolors) {
        GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_pack_start(GTK_BOX(row), label_with_class(mi->ncolors == 1 ? "Colour" : "Colours", NULL),
                           FALSE, FALSE, 0);
        for (int i = 0; i < mi->ncolors; i++) {
            GdkRGBA def = { 1.0, 0.286, 0.341, 1.0 };
            GtkWidget *b = gtk_color_button_new_with_rgba(&def);
            gtk_widget_set_size_request(b, 46, 34);
            char tip[32];
            snprintf(tip, sizeof tip, "Colour %d", i + 1);
            gtk_widget_set_tooltip_text(b, tip);
            g_object_set_data(G_OBJECT(b), "slot", GINT_TO_POINTER(m + 1));
            g_signal_connect(b, "color-set", G_CALLBACK(on_color), a);
            a->btn[m][i] = b;
            gtk_box_pack_start(GTK_BOX(row), b, FALSE, FALSE, 0);
        }
        gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    }

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(row), label_with_class("Speed", NULL), FALSE, FALSE, 0);
    GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 1, 7, 1);
    gtk_scale_set_draw_value(GTK_SCALE(sc), FALSE);
    gtk_range_set_round_digits(GTK_RANGE(sc), 0);
    gtk_range_set_value(GTK_RANGE(sc), 4);
    gtk_widget_set_hexpand(sc, TRUE);
    for (int v = 1; v <= 7; v++) {
        char t[16];
        snprintf(t, sizeof t, v == 1 ? "1 slow" : v == 7 ? "7 fast" : "%d", v);
        gtk_scale_add_mark(GTK_SCALE(sc), v, GTK_POS_BOTTOM, t);
    }
    g_object_set_data(G_OBJECT(sc), "slot", GINT_TO_POINTER(m + 1));
    if (mi->has_speed) {
        g_signal_connect(sc, "value-changed", G_CALLBACK(on_speed), a);
    } else {
        gtk_widget_set_sensitive(sc, FALSE);
        gtk_widget_set_tooltip_text(sc, "The bar doesn't expose a speed setting for this mode");
    }
    a->speed[m] = sc;
    gtk_box_pack_start(GTK_BOX(row), sc, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(box), row, FALSE, FALSE, 0);
    if (!mi->has_speed)
        gtk_box_pack_start(GTK_BOX(box),
            label_with_class("Speed isn't adjustable in this mode (the bar doesn't report one).", "dim"),
            FALSE, FALSE, 0);
    return box;
}

static const char *CSS =
    "window { }"
    ".title { font-size: 22px; font-weight: 700; }"
    ".mode-title { font-size: 16px; font-weight: 700; }"
    ".status-ok { color: #3fb950; font-weight: 600; }"
    ".status-bad { color: #f85149; font-weight: 600; }"
    ".status-warn { color: #d29922; font-weight: 600; }"
    ".card { padding: 14px; border-radius: 10px; background: alpha(@theme_fg_color, 0.06); }"
    ".dim { opacity: 0.6; }"
    ".author { opacity: 0.35; font-size: 11px; }";

static void build_ui(App *a)
{
    GtkCssProvider *css = gtk_css_provider_new();
    gtk_css_provider_load_from_data(css, CSS, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                              GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    a->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(a->win), "GS5 Control for Linux");
    gtk_window_set_default_size(GTK_WINDOW(a->win), 680, 470);
    g_signal_connect(a->win, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(root), 18);
    gtk_container_add(GTK_CONTAINER(a->win), root);

    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(head), label_with_class("GS5 Control for Linux 1.0", "title"), FALSE, FALSE, 0);
    a->status = gtk_label_new("Device: Disconnected");
    gtk_widget_set_halign(a->status, GTK_ALIGN_END);
    gtk_widget_set_hexpand(a->status, TRUE);
    gtk_box_pack_start(GTK_BOX(head), a->status, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(root), head, FALSE, FALSE, 0);

    a->body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_box_pack_start(GTK_BOX(root), a->body, TRUE, TRUE, 0);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 22);
    gtk_style_context_add_class(gtk_widget_get_style_context(top), "card");

    GtkWidget *g1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(g1), gtk_label_new("Super Wide"), FALSE, FALSE, 0);
    a->sw_wide = gtk_switch_new();
    gtk_box_pack_start(GTK_BOX(g1), a->sw_wide, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(top), g1, FALSE, FALSE, 0);

    GtkWidget *g2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(g2), gtk_label_new("Lighting"), FALSE, FALSE, 0);
    a->sw_light = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(a->sw_light), TRUE);
    gtk_box_pack_start(GTK_BOX(g2), a->sw_light, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(top), g2, FALSE, FALSE, 0);

    GtkWidget *g3 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(g3), gtk_label_new("Brightness"), FALSE, FALSE, 0);
    a->sc_bright = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_value_pos(GTK_SCALE(a->sc_bright), GTK_POS_RIGHT);
    gtk_range_set_round_digits(GTK_RANGE(a->sc_bright), 0);
    gtk_range_set_value(GTK_RANGE(a->sc_bright), 100);
    gtk_widget_set_hexpand(a->sc_bright, TRUE);
    gtk_box_pack_start(GTK_BOX(g3), a->sc_bright, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(top), g3, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(a->body), top, FALSE, FALSE, 0);

    GtkWidget *mrow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_pack_start(GTK_BOX(mrow), label_with_class("Mode", NULL), FALSE, FALSE, 0);
    a->combo_mode = gtk_combo_box_text_new();
    for (int m = 0; m < NUM_MODES; m++) {
        char t[48];
        snprintf(t, sizeof t, "%d. %s", m + 1, MODES[m].name);
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(a->combo_mode), t);
    }
    gtk_widget_set_size_request(a->combo_mode, 220, -1);
    gtk_box_pack_start(GTK_BOX(mrow), a->combo_mode, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(a->body), mrow, FALSE, FALSE, 0);

    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(card), "card");
    a->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(a->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(a->stack), 120);
    GtkWidget *none = label_with_class(
        "Pick a mode above to begin.\n"
        "(The bar's current mode can't be read at startup, so it is only shown once you choose one\n"
        "or press the LED button on the bar.)", "dim");
    gtk_stack_add_named(GTK_STACK(a->stack), none, "none");
    for (int m = 0; m < NUM_MODES; m++) {
        char name[8];
        snprintf(name, sizeof name, "m%d", m + 1);
        gtk_stack_add_named(GTK_STACK(a->stack), make_mode_page(a, m), name);
    }
    gtk_box_pack_start(GTK_BOX(card), a->stack, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(a->body), card, TRUE, TRUE, 0);

    GtkWidget *foot = label_with_class("Author: github.com/gzowski", "author");
    gtk_widget_set_halign(foot, GTK_ALIGN_END);
    gtk_box_pack_end(GTK_BOX(root), foot, FALSE, FALSE, 0);

    g_signal_connect(a->combo_mode, "changed", G_CALLBACK(on_mode_changed), a);
    g_signal_connect(a->sw_wide, "notify::active", G_CALLBACK(on_wide), a);
    g_signal_connect(a->sw_light, "notify::active", G_CALLBACK(on_light), a);
    g_signal_connect(a->sc_bright, "value-changed", G_CALLBACK(on_bright), a);

    show_mode_page(a, 0);
    set_status(a);
    gtk_widget_show_all(a->win);
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    App a = { .fd = -1, .state = ST_DISCONNECTED };
    a.debug = g_getenv("GS5_DEBUG") != NULL;
    build_ui(&a);
    poll_device(&a);
    g_timeout_add_seconds(1, poll_device, &a);
    gtk_main();
    if (a.fd >= 0) close(a.fd);
    return 0;
}
