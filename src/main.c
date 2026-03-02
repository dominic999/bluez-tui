#include <errno.h>
#include <ncurses.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <systemd/sd-bus.h>
#include <unistd.h>

#define STATUS_LEN 256

/*
 * Data model:
 * - We keep a flat list of BlueZ Device1 objects in memory.
 * - Two UI sections are derived on the fly: connected vs discovered.
 *
 * Runtime flow:
 * - Connect to system D-Bus and subscribe to BlueZ signals.
 * - Load initial objects via GetManagedObjects.
 * - Enter UI loop: process D-Bus, rebuild lists, draw, handle input.
 */

typedef struct Device {
    char *path;     /* D-Bus object path: /org/bluez/hciX/dev_... */
    char *addr;     /* MAC address (may be derived from path) */
    char *name;     /* BlueZ Device1.Name */
    char *alias;    /* BlueZ Device1.Alias */
    bool connected; /* Device1.Connected */
    bool paired;    /* Device1.Paired */
    bool trusted;   /* Device1.Trusted */
    bool has_rssi;  /* true if RSSI has been observed */
    int16_t rssi;   /* Device1.RSSI */
} Device;

typedef struct {
    Device *items; /* flat storage for all devices */
    size_t len;
    size_t cap;
} DeviceList;

typedef struct {
    Device **items; /* pointers into DeviceList for UI sections */
    size_t len;
    size_t cap;
} DeviceRefList;

typedef struct {
    int section; /* 0 = connected, 1 = discovered */
    size_t sel_connected;
    size_t sel_discovered;
    size_t scroll_connected;
    size_t scroll_discovered;
    bool show_unnamed; /* toggle to show devices without name/alias */
    char status[STATUS_LEN];
} UIState;

static sd_bus *bus = NULL;
static DeviceList devices;
static char *adapter_path = NULL;
static char *adapter_name = NULL;
static bool adapter_powered = true;
static bool discovering = false;

/* Print error and exit after shutting down ncurses. */
static void die(const char *msg) {
    endwin();
    fprintf(stderr, "%s\n", msg);
    exit(1);
}

/* realloc with a hard abort on OOM. */
static void *xrealloc(void *p, size_t n) {
    void *r = realloc(p, n);
    if (!r) {
        die("out of memory");
    }
    return r;
}

/* strdup with a hard abort on OOM. */
static char *xstrdup(const char *s) {
    if (!s) {
        return NULL;
    }
    char *r = strdup(s);
    if (!r) {
        die("out of memory");
    }
    return r;
}

/* Replace a heap string only if the content changed. */
static void update_str(char **dst, const char *src) {
    if (!src) {
        return;
    }
    if (*dst && strcmp(*dst, src) == 0) {
        return;
    }
    free(*dst);
    *dst = xstrdup(src);
}

/* Free all heap fields of a Device. */
static void device_free(Device *d) {
    free(d->path);
    free(d->addr);
    free(d->name);
    free(d->alias);
    memset(d, 0, sizeof(*d));
}

/* Convert /org/bluez/hciX/dev_AA_BB_CC_DD_EE_FF -> AA:BB:CC:DD:EE:FF */
static char *addr_from_path(const char *path) {
    if (!path) {
        return NULL;
    }
    const char *seg = strrchr(path, '/');
    seg = seg ? seg + 1 : path;
    if (strncmp(seg, "dev_", 4) != 0) {
        return NULL;
    }
    seg += 4;
    size_t len = strlen(seg);
    if (len == 0) {
        return NULL;
    }
    char *addr = malloc(len + 1);
    if (!addr) {
        die("out of memory");
    }
    for (size_t i = 0; i < len; i++) {
        addr[i] = (seg[i] == '_') ? ':' : seg[i];
    }
    addr[len] = '\0';
    return addr;
}

/* Initialize an empty device list. */
static void device_list_init(DeviceList *list) {
    memset(list, 0, sizeof(*list));
}

/* Free all devices and the list storage. */
static void device_list_free(DeviceList *list) {
    for (size_t i = 0; i < list->len; i++) {
        device_free(&list->items[i]);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

/* Find a device by D-Bus object path. */
static Device *device_list_find(DeviceList *list, const char *path) {
    for (size_t i = 0; i < list->len; i++) {
        if (list->items[i].path && strcmp(list->items[i].path, path) == 0) {
            return &list->items[i];
        }
    }
    return NULL;
}

/* Get existing device by path or create a new one. */
static Device *device_list_get_or_add(DeviceList *list, const char *path) {
    Device *d = device_list_find(list, path);
    if (d) {
        return d;
    }
    if (list->len == list->cap) {
        size_t new_cap = list->cap ? list->cap * 2 : 16;
        list->items = xrealloc(list->items, new_cap * sizeof(Device));
        list->cap = new_cap;
    }
    d = &list->items[list->len++];
    memset(d, 0, sizeof(*d));
    d->path = xstrdup(path);
    d->addr = addr_from_path(path);
    return d;
}

/* Remove a device from the list by path. */
static void device_list_remove(DeviceList *list, const char *path) {
    for (size_t i = 0; i < list->len; i++) {
        if (list->items[i].path && strcmp(list->items[i].path, path) == 0) {
            device_free(&list->items[i]);
            if (i != list->len - 1) {
                list->items[i] = list->items[list->len - 1];
            }
            list->len--;
            return;
        }
    }
}

/* Initialize an empty reference list. */
static void reflist_init(DeviceRefList *list) {
    memset(list, 0, sizeof(*list));
}

/* Free a reference list (does not free the devices themselves). */
static void reflist_free(DeviceRefList *list) {
    free(list->items);
    memset(list, 0, sizeof(*list));
}

/* Reset list length to zero (keeps capacity). */
static void reflist_clear(DeviceRefList *list) {
    list->len = 0;
}

/* Push a device pointer into a reference list. */
static void reflist_push(DeviceRefList *list, Device *d) {
    if (list->len == list->cap) {
        size_t new_cap = list->cap ? list->cap * 2 : 16;
        list->items = xrealloc(list->items, new_cap * sizeof(Device *));
        list->cap = new_cap;
    }
    list->items[list->len++] = d;
}

/* Best-effort display name for UI. */
static const char *device_display_name(const Device *d) {
    if (d->alias && d->alias[0]) {
        return d->alias;
    }
    if (d->name && d->name[0]) {
        return d->name;
    }
    if (d->addr && d->addr[0]) {
        return d->addr;
    }
    return d->path ? d->path : "(unknown)";
}

/* Sort by human-friendly key (alias/name/address/path). */
static const char *device_sort_key(const Device *d) {
    if (d->alias && d->alias[0]) {
        return d->alias;
    }
    if (d->name && d->name[0]) {
        return d->name;
    }
    if (d->addr && d->addr[0]) {
        return d->addr;
    }
    return d->path ? d->path : "";
}

/* qsort comparator for Device* by display key. */
static int device_ptr_cmp(const void *a, const void *b) {
    const Device *da = *(Device *const *)a;
    const Device *db = *(Device *const *)b;
    return strcasecmp(device_sort_key(da), device_sort_key(db));
}

/* Split the flat list into two sections for UI rendering. */
static void build_sections(DeviceList *all, DeviceRefList *connected_list,
                           DeviceRefList *discovered_list, bool show_unnamed) {
    reflist_clear(connected_list);
    reflist_clear(discovered_list);
    for (size_t i = 0; i < all->len; i++) {
        Device *d = &all->items[i];
        /* Skip devices without a human-readable name/alias unless toggled. */
        if (!show_unnamed && (!d->alias || !d->alias[0]) && (!d->name || !d->name[0])) {
            continue;
        }
        if (d->connected) {
            reflist_push(connected_list, d);
        } else {
            reflist_push(discovered_list, d);
        }
    }
    if (connected_list->len > 1) {
        qsort(connected_list->items, connected_list->len, sizeof(Device *), device_ptr_cmp);
    }
    if (discovered_list->len > 1) {
        qsort(discovered_list->items, discovered_list->len, sizeof(Device *), device_ptr_cmp);
    }
}

/* Update the status bar message. */
static void set_status(UIState *ui, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(ui->status, sizeof(ui->status), fmt, args);
    va_end(args);
}

static void normalize_selection(UIState *ui, const DeviceRefList *conn,
                                const DeviceRefList *disc) {
    /* Keep selection/scroll within bounds and auto-switch empty sections. */
    if (conn->len == 0) {
        ui->sel_connected = 0;
    } else if (ui->sel_connected >= conn->len) {
        ui->sel_connected = conn->len - 1;
    }

    if (disc->len == 0) {
        ui->sel_discovered = 0;
    } else if (ui->sel_discovered >= disc->len) {
        ui->sel_discovered = disc->len - 1;
    }

    if (ui->scroll_connected > ui->sel_connected) {
        ui->scroll_connected = ui->sel_connected;
    }
    if (ui->scroll_discovered > ui->sel_discovered) {
        ui->scroll_discovered = ui->sel_discovered;
    }

    if (ui->section == 0 && conn->len == 0 && disc->len > 0) {
        ui->section = 1;
    } else if (ui->section == 1 && disc->len == 0 && conn->len > 0) {
        ui->section = 0;
    }
}

static void format_device_line(const Device *d, char *buf, size_t n) {
    /* Render a single line with flags and optional RSSI. */
    char flags[8];
    size_t f = 0;
    if (d->paired) {
        flags[f++] = 'P';
    }
    if (d->trusted) {
        flags[f++] = 'T';
    }
    if (d->connected) {
        flags[f++] = 'C';
    }
    flags[f] = '\0';

    const char *name = NULL;
    if (d->alias && d->alias[0]) {
        name = d->alias;
    } else if (d->name && d->name[0]) {
        name = d->name;
    }

    if (d->has_rssi) {
        if (name && d->addr && d->addr[0]) {
            snprintf(buf, n, "%s [%s] %s rssi=%d", name, flags, d->addr, d->rssi);
        } else {
            snprintf(buf, n, "%s [%s] rssi=%d", device_display_name(d), flags, d->rssi);
        }
    } else {
        if (name && d->addr && d->addr[0]) {
            snprintf(buf, n, "%s [%s] %s", name, flags, d->addr);
        } else {
            snprintf(buf, n, "%s [%s]", device_display_name(d), flags);
        }
    }
}

static void draw_list(const DeviceRefList *list, int start_y, int end_y,
                      int width, bool active, size_t sel, size_t *scroll) {
    /* Render a scrolling list with an active selection. */
    if (start_y > end_y || width <= 0) {
        return;
    }

    int visible = end_y - start_y + 1;
    if (list->len == 0) {
        return;
    }

    if (*scroll > sel) {
        *scroll = sel;
    }
    if (sel >= *scroll + (size_t)visible) {
        *scroll = sel - visible + 1;
    }

    for (int i = 0; i < visible; i++) {
        size_t idx = *scroll + (size_t)i;
        if (idx >= list->len) {
            break;
        }
        int y = start_y + i;
        Device *d = list->items[idx];
        char line[256];
        format_device_line(d, line, sizeof(line));
        if (active && idx == sel) {
            attron(A_REVERSE);
        }
        mvaddnstr(y, 2, line, width - 2);
        if (active && idx == sel) {
            attroff(A_REVERSE);
        }
    }
}

static void draw_ui(UIState *ui, const DeviceRefList *conn,
                    const DeviceRefList *disc) {
    /* Layout: header + connected section + discovered section + status bar. */
    int h, w;
    getmaxyx(stdscr, h, w);
    erase();

    mvaddnstr(0, 0, "bluetu - Bluetooth TUI", w);
    if (adapter_name) {
        mvprintw(1, 0, "Adapter: %s | Powered: %s | Discovering: %s", adapter_name,
                 adapter_powered ? "yes" : "no", discovering ? "yes" : "no");
    } else {
        mvprintw(1, 0, "Adapter: - | Powered: %s | Discovering: %s",
                 adapter_powered ? "yes" : "no", discovering ? "yes" : "no");
    }
    mvaddnstr(2, 0, "Keys: Up/Down move  Tab switch  Enter connect/disconnect  s scan  p power  u unnamed  q quit", w);

    int conn_header_y = 3;
    int disc_header_y = h / 2;
    if (disc_header_y <= conn_header_y + 1) {
        disc_header_y = conn_header_y + 2;
    }

    mvaddnstr(conn_header_y, 0, "Connected", w);
    mvaddnstr(disc_header_y, 0, "Discovered", w);

    int conn_start = conn_header_y + 1;
    int conn_end = disc_header_y - 1;
    int disc_start = disc_header_y + 1;
    int disc_end = h - 2;

    draw_list(conn, conn_start, conn_end, w, ui->section == 0, ui->sel_connected,
              &ui->scroll_connected);
    draw_list(disc, disc_start, disc_end, w, ui->section == 1, ui->sel_discovered,
              &ui->scroll_discovered);

    if (h > 1) {
        mvaddnstr(h - 1, 0, ui->status, w);
    }

    refresh();
}

static int parse_device_props(sd_bus_message *m, Device *dev) {
    /* Parse org.bluez.Device1 properties from a{sv}. */
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (r < 0) {
        return r;
    }

    while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
        const char *key = NULL;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) {
            return r;
        }

        r = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, NULL);
        if (r < 0) {
            return r;
        }

        char type = 0;
        sd_bus_message_peek_type(m, &type, NULL);

        if (strcmp(key, "Address") == 0 && type == SD_BUS_TYPE_STRING) {
            const char *v = NULL;
            sd_bus_message_read(m, "s", &v);
            update_str(&dev->addr, v);
        } else if (strcmp(key, "Name") == 0 && type == SD_BUS_TYPE_STRING) {
            const char *v = NULL;
            sd_bus_message_read(m, "s", &v);
            update_str(&dev->name, v);
        } else if (strcmp(key, "Alias") == 0 && type == SD_BUS_TYPE_STRING) {
            const char *v = NULL;
            sd_bus_message_read(m, "s", &v);
            update_str(&dev->alias, v);
        } else if (strcmp(key, "Connected") == 0 && type == SD_BUS_TYPE_BOOLEAN) {
            int b = 0;
            sd_bus_message_read(m, "b", &b);
            dev->connected = b;
        } else if (strcmp(key, "Paired") == 0 && type == SD_BUS_TYPE_BOOLEAN) {
            int b = 0;
            sd_bus_message_read(m, "b", &b);
            dev->paired = b;
        } else if (strcmp(key, "Trusted") == 0 && type == SD_BUS_TYPE_BOOLEAN) {
            int b = 0;
            sd_bus_message_read(m, "b", &b);
            dev->trusted = b;
        } else if (strcmp(key, "RSSI") == 0 && type == SD_BUS_TYPE_INT16) {
            int16_t rssi = 0;
            sd_bus_message_read(m, "n", &rssi);
            dev->rssi = rssi;
            dev->has_rssi = true;
        } else {
            sd_bus_message_skip(m, NULL);
        }

        sd_bus_message_exit_container(m); /* variant */
        sd_bus_message_exit_container(m); /* dict entry */
    }

    sd_bus_message_exit_container(m); /* array */
    return 0;
}

static int parse_adapter_props(sd_bus_message *m) {
    /* Parse org.bluez.Adapter1 properties from a{sv}. */
    int r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sv}");
    if (r < 0) {
        return r;
    }

    while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sv")) > 0) {
        const char *key = NULL;
        r = sd_bus_message_read(m, "s", &key);
        if (r < 0) {
            return r;
        }

        r = sd_bus_message_enter_container(m, SD_BUS_TYPE_VARIANT, NULL);
        if (r < 0) {
            return r;
        }

        char type = 0;
        sd_bus_message_peek_type(m, &type, NULL);

        if (strcmp(key, "Discovering") == 0 && type == SD_BUS_TYPE_BOOLEAN) {
            int b = 0;
            sd_bus_message_read(m, "b", &b);
            discovering = b;
        } else if (strcmp(key, "Powered") == 0 && type == SD_BUS_TYPE_BOOLEAN) {
            int b = 0;
            sd_bus_message_read(m, "b", &b);
            adapter_powered = b;
        } else if (strcmp(key, "Name") == 0 && type == SD_BUS_TYPE_STRING) {
            const char *v = NULL;
            sd_bus_message_read(m, "s", &v);
            update_str(&adapter_name, v);
        } else if (strcmp(key, "Alias") == 0 && type == SD_BUS_TYPE_STRING) {
            const char *v = NULL;
            sd_bus_message_read(m, "s", &v);
            update_str(&adapter_name, v);
        } else {
            sd_bus_message_skip(m, NULL);
        }

        sd_bus_message_exit_container(m); /* variant */
        sd_bus_message_exit_container(m); /* dict entry */
    }

    sd_bus_message_exit_container(m); /* array */
    return 0;
}

/* Signal handler for org.freedesktop.DBus.ObjectManager.InterfacesAdded. */
static int handle_interfaces_added(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata;
    (void)ret_error;

    const char *path = NULL;
    int r = sd_bus_message_read(m, "o", &path);
    if (r < 0) {
        return r;
    }

    /* ObjectManager.InterfacesAdded: add devices/adapters and read their properties. */
    r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "{sa{sv}}");
    if (r < 0) {
        return r;
    }

    while ((r = sd_bus_message_enter_container(m, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
        const char *iface = NULL;
        r = sd_bus_message_read(m, "s", &iface);
        if (r < 0) {
            return r;
        }

        if (strcmp(iface, "org.bluez.Device1") == 0) {
            Device *d = device_list_get_or_add(&devices, path);
            r = parse_device_props(m, d);
            if (r < 0) {
                return r;
            }
        } else if (strcmp(iface, "org.bluez.Adapter1") == 0) {
            if (!adapter_path) {
                adapter_path = xstrdup(path);
            }
            r = parse_adapter_props(m);
            if (r < 0) {
                return r;
            }
        } else {
            sd_bus_message_skip(m, "a{sv}");
        }

        sd_bus_message_exit_container(m); /* dict entry */
    }

    sd_bus_message_exit_container(m); /* array */
    return 0;
}

/* Signal handler for org.freedesktop.DBus.ObjectManager.InterfacesRemoved. */
static int handle_interfaces_removed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata;
    (void)ret_error;

    const char *path = NULL;
    int r = sd_bus_message_read(m, "o", &path);
    if (r < 0) {
        return r;
    }

    /* ObjectManager.InterfacesRemoved: drop devices when Device1 vanishes. */
    r = sd_bus_message_enter_container(m, SD_BUS_TYPE_ARRAY, "s");
    if (r < 0) {
        return r;
    }

    const char *iface = NULL;
    while ((r = sd_bus_message_read(m, "s", &iface)) > 0) {
        if (strcmp(iface, "org.bluez.Device1") == 0) {
            device_list_remove(&devices, path);
        }
    }

    sd_bus_message_exit_container(m); /* array */
    return 0;
}

/* Signal handler for org.freedesktop.DBus.Properties.PropertiesChanged. */
static int handle_properties_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
    (void)userdata;
    (void)ret_error;

    const char *iface = NULL;
    int r = sd_bus_message_read(m, "s", &iface);
    if (r < 0) {
        return r;
    }

    /* PropertiesChanged for Device1/Adapter1: update cached state. */
    const char *path = sd_bus_message_get_path(m);
    if (path && strcmp(iface, "org.bluez.Device1") == 0) {
        Device *d = device_list_get_or_add(&devices, path);
        r = parse_device_props(m, d);
        if (r < 0) {
            return r;
        }
    } else if (strcmp(iface, "org.bluez.Adapter1") == 0) {
        r = parse_adapter_props(m);
        if (r < 0) {
            return r;
        }
    } else {
        sd_bus_message_skip(m, "a{sv}");
    }

    sd_bus_message_skip(m, "as");
    return 0;
}

static int load_managed_objects(void) {
    /* Initial snapshot: read all objects under org.bluez. */
    sd_bus_message *reply = NULL;
    sd_bus_error err = SD_BUS_ERROR_NULL;
    int r = sd_bus_call_method(bus, "org.bluez", "/",
                               "org.freedesktop.DBus.ObjectManager",
                               "GetManagedObjects", &err, &reply, "");
    if (r < 0) {
        fprintf(stderr, "GetManagedObjects failed: %s\n", err.message ? err.message : strerror(-r));
        sd_bus_error_free(&err);
        return r;
    }

    r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "{oa{sa{sv}}}");
    if (r < 0) {
        sd_bus_message_unref(reply);
        sd_bus_error_free(&err);
        return r;
    }

    while ((r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_DICT_ENTRY, "oa{sa{sv}}")) > 0) {
        const char *path = NULL;
        r = sd_bus_message_read(reply, "o", &path);
        if (r < 0) {
            break;
        }

        r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY, "{sa{sv}}");
        if (r < 0) {
            break;
        }

        while ((r = sd_bus_message_enter_container(reply, SD_BUS_TYPE_DICT_ENTRY, "sa{sv}")) > 0) {
            const char *iface = NULL;
            r = sd_bus_message_read(reply, "s", &iface);
            if (r < 0) {
                break;
            }

            if (strcmp(iface, "org.bluez.Device1") == 0) {
                Device *d = device_list_get_or_add(&devices, path);
                r = parse_device_props(reply, d);
                if (r < 0) {
                    break;
                }
            } else if (strcmp(iface, "org.bluez.Adapter1") == 0) {
                if (!adapter_path) {
                    adapter_path = xstrdup(path);
                }
                r = parse_adapter_props(reply);
                if (r < 0) {
                    break;
                }
            } else {
                sd_bus_message_skip(reply, "a{sv}");
            }

            sd_bus_message_exit_container(reply); /* dict entry */
        }

        sd_bus_message_exit_container(reply); /* array */
        sd_bus_message_exit_container(reply); /* dict entry */
    }

    sd_bus_message_exit_container(reply); /* array */
    sd_bus_message_unref(reply);
    sd_bus_error_free(&err);
    return 0;
}

static int call_adapter_method(const char *method, UIState *ui) {
    /* Adapter1 methods like StartDiscovery/StopDiscovery. */
    if (!adapter_path) {
        set_status(ui, "no adapter");
        return -ENODEV;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.bluez", adapter_path,
                               "org.bluez.Adapter1", method, &err, &reply, "");
    if (r < 0) {
        set_status(ui, "%s failed: %s", method,
                   err.message ? err.message : strerror(-r));
    } else {
        set_status(ui, "%s ok", method);
    }

    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return r;
}

static int set_adapter_power(UIState *ui, bool on) {
    /* Set Adapter1.Powered via org.freedesktop.DBus.Properties.Set. */
    if (!adapter_path) {
        set_status(ui, "no adapter");
        return -ENODEV;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.bluez", adapter_path,
                               "org.freedesktop.DBus.Properties", "Set", &err, &reply,
                               "ssv", "org.bluez.Adapter1", "Powered", "b", on);
    if (r < 0) {
        set_status(ui, "power %s failed: %s", on ? "on" : "off",
                   err.message ? err.message : strerror(-r));
    } else {
        adapter_powered = on;
        set_status(ui, "power %s", on ? "on" : "off");
    }

    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return r;
}

static int call_device_method(Device *d, const char *method, UIState *ui) {
    /* Device1 methods like Connect/Disconnect. */
    if (!d || !d->path) {
        set_status(ui, "no device selected");
        return -ENODEV;
    }

    sd_bus_error err = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    int r = sd_bus_call_method(bus, "org.bluez", d->path,
                               "org.bluez.Device1", method, &err, &reply, "");
    if (r < 0) {
        set_status(ui, "%s failed: %s", method,
                   err.message ? err.message : strerror(-r));
    } else {
        set_status(ui, "%s ok: %s", method, device_display_name(d));
    }

    sd_bus_error_free(&err);
    sd_bus_message_unref(reply);
    return r;
}

static void handle_input(UIState *ui, DeviceRefList *conn, DeviceRefList *disc, int ch) {
    /* Keyboard interaction -> state mutations + D-Bus calls. */
    if (ch == ERR) {
        return;
    }

    if (ch == 'q' || ch == 'Q') {
        endwin();
        device_list_free(&devices);
        reflist_free(conn);
        reflist_free(disc);
        sd_bus_unref(bus);
        free(adapter_path);
        free(adapter_name);
        exit(0);
    }

    if (ch == '\t') {
        ui->section = ui->section == 0 ? 1 : 0;
        return;
    }

    if (ch == KEY_UP) {
        if (ui->section == 0 && ui->sel_connected > 0) {
            ui->sel_connected--;
        } else if (ui->section == 1 && ui->sel_discovered > 0) {
            ui->sel_discovered--;
        }
        return;
    }

    if (ch == KEY_DOWN) {
        if (ui->section == 0 && ui->sel_connected + 1 < conn->len) {
            ui->sel_connected++;
        } else if (ui->section == 1 && ui->sel_discovered + 1 < disc->len) {
            ui->sel_discovered++;
        }
        return;
    }

    if (ch == 's' || ch == 'S') {
        if (!adapter_powered) {
            set_status(ui, "adapter powered off");
            return;
        }
        if (discovering) {
            call_adapter_method("StopDiscovery", ui);
        } else {
            call_adapter_method("StartDiscovery", ui);
        }
        return;
    }

    if (ch == 'p' || ch == 'P') {
        set_adapter_power(ui, !adapter_powered);
        return;
    }

    if (ch == 'u' || ch == 'U') {
        ui->show_unnamed = !ui->show_unnamed;
        set_status(ui, "show unnamed: %s", ui->show_unnamed ? "on" : "off");
        return;
    }

    if (ch == '\n' || ch == KEY_ENTER || ch == 13) {
        Device *d = NULL;
        if (ui->section == 0) {
            if (conn->len == 0) {
                set_status(ui, "no connected devices");
                return;
            }
            d = conn->items[ui->sel_connected];
        } else {
            if (disc->len == 0) {
                set_status(ui, "no discovered devices");
                return;
            }
            d = disc->items[ui->sel_discovered];
        }

        if (d->connected) {
            call_device_method(d, "Disconnect", ui);
        } else {
            call_device_method(d, "Connect", ui);
        }
        return;
    }
}

int main(void) {
    device_list_init(&devices);

    /* Connect to system bus and subscribe to BlueZ signals. */
    int r = sd_bus_open_system(&bus);
    if (r < 0) {
        fprintf(stderr, "Failed to connect to system bus: %s\n", strerror(-r));
        return 1;
    }

    r = sd_bus_add_match(bus, NULL,
                         "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager',"
                         "member='InterfacesAdded',path_namespace='/org/bluez'",
                         handle_interfaces_added, NULL);
    if (r < 0) {
        fprintf(stderr, "Failed to add InterfacesAdded match: %s\n", strerror(-r));
        return 1;
    }

    r = sd_bus_add_match(bus, NULL,
                         "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.ObjectManager',"
                         "member='InterfacesRemoved',path_namespace='/org/bluez'",
                         handle_interfaces_removed, NULL);
    if (r < 0) {
        fprintf(stderr, "Failed to add InterfacesRemoved match: %s\n", strerror(-r));
        return 1;
    }

    r = sd_bus_add_match(bus, NULL,
                         "type='signal',sender='org.bluez',interface='org.freedesktop.DBus.Properties',"
                         "member='PropertiesChanged',path_namespace='/org/bluez'",
                         handle_properties_changed, NULL);
    if (r < 0) {
        fprintf(stderr, "Failed to add PropertiesChanged match: %s\n", strerror(-r));
        return 1;
    }

    r = load_managed_objects();
    if (r < 0) {
        return 1;
    }

    if (!adapter_path) {
        fprintf(stderr, "No Bluetooth adapter found (no org.bluez.Adapter1).\n");
        return 1;
    }

    UIState ui;
    memset(&ui, 0, sizeof(ui));
    set_status(&ui, "ready");

    DeviceRefList conn;
    DeviceRefList disc;
    reflist_init(&conn);
    reflist_init(&disc);

    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    nodelay(stdscr, TRUE);

    /* Auto-start discovery only if the adapter is powered. */
    if (adapter_powered) {
        call_adapter_method("StartDiscovery", &ui);
    } else {
        set_status(&ui, "adapter powered off (press p to enable)");
    }

    while (1) {
        /* Pump D-Bus, rebuild UI lists, draw, then block on poll(). */
        while ((r = sd_bus_process(bus, NULL)) > 0) {
        }

        build_sections(&devices, &conn, &disc, ui.show_unnamed);
        normalize_selection(&ui, &conn, &disc);
        draw_ui(&ui, &conn, &disc);

        int ch = getch();
        handle_input(&ui, &conn, &disc, ch);

        int fd = sd_bus_get_fd(bus);
        int events = sd_bus_get_events(bus);
        uint64_t timeout = 0;
        int timeout_ms = 100;
        if (sd_bus_get_timeout(bus, &timeout) >= 0 && timeout != (uint64_t)-1) {
            int t = (int)(timeout / 1000);
            if (t < timeout_ms) {
                timeout_ms = t;
            }
        }

        struct pollfd pfd = {
            .fd = fd,
            .events = events,
        };
        poll(&pfd, 1, timeout_ms);
    }

    endwin();
    device_list_free(&devices);
    reflist_free(&conn);
    reflist_free(&disc);
    sd_bus_unref(bus);
    free(adapter_path);
    free(adapter_name);
    return 0;
}
