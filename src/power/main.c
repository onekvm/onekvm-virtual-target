/* SPDX-License-Identifier: GPL-2.0-or-later */

/*
 * Power provider for the simulated controlled host.
 *
 * Implements the OneKVM org.onekvm.Device1 power contract. The "machine" is the
 * desktop container's systemd unit: power buttons start and stop it, reset
 * restarts it, and the PWR LED follows its active state.
 */

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <systemd/sd-bus.h>

#define BUS_NAME "org.onekvm.Device.SimPower1"
#define OBJECT_PATH "/org/onekvm/Device1"
#define INTERFACE "org.onekvm.Device1"

#define SYSTEMD_BUS "org.freedesktop.systemd1"
#define SYSTEMD_PATH "/org/freedesktop/systemd1"
#define SYSTEMD_MANAGER "org.freedesktop.systemd1.Manager"
#define SYSTEMD_UNIT "org.freedesktop.systemd1.Unit"

#define DEFAULT_UNIT "onekvm-sim-desktop.service"

struct service {
    sd_bus *bus;
    const char *unit;
    char unit_path[256];
    int last_powered; /* -1 unknown */
};

static volatile sig_atomic_t g_stop;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static bool unit_path(struct service *s)
{
    sd_bus_error error = SD_BUS_ERROR_NULL;
    sd_bus_message *reply = NULL;
    const char *path = NULL;
    int r;

    if (s->unit_path[0] != '\0') {
        return true;
    }
    r = sd_bus_call_method(s->bus, SYSTEMD_BUS, SYSTEMD_PATH, SYSTEMD_MANAGER, "LoadUnit", &error,
                           &reply, "s", s->unit);
    if (r >= 0 && sd_bus_message_read(reply, "o", &path) >= 0 && path != NULL) {
        snprintf(s->unit_path, sizeof(s->unit_path), "%s", path);
    }
    sd_bus_message_unref(reply);
    sd_bus_error_free(&error);
    return s->unit_path[0] != '\0';
}

static bool is_powered(struct service *s)
{
    char *state = NULL;
    bool powered = false;

    if (!unit_path(s)) {
        return false;
    }
    if (sd_bus_get_property_string(s->bus, SYSTEMD_BUS, s->unit_path, SYSTEMD_UNIT, "ActiveState",
                                   NULL, &state) >= 0 && state != NULL) {
        powered = strcmp(state, "active") == 0 || strcmp(state, "activating") == 0 ||
                  strcmp(state, "reloading") == 0;
    }
    free(state);
    return powered;
}

static const char *state_json(bool powered)
{
    return powered ? "{\"pwr_led\":true}" : "{\"pwr_led\":false}";
}

static int manager_call(struct service *s, const char *method, sd_bus_error *error,
                        const char *signature, const char *a, const char *b, int c)
{
    if (strcmp(signature, "ss") == 0) {
        return sd_bus_call_method(s->bus, SYSTEMD_BUS, SYSTEMD_PATH, SYSTEMD_MANAGER, method, error,
                                  NULL, "ss", a, b);
    }
    return sd_bus_call_method(s->bus, SYSTEMD_BUS, SYSTEMD_PATH, SYSTEMD_MANAGER, method, error,
                              NULL, "ssi", a, b, c);
}

static int method_action(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    struct service *s = userdata;
    const char *action = NULL;
    bool powered;
    int r = sd_bus_message_read(message, "s", &action);

    if (r < 0) {
        return r;
    }
    powered = is_powered(s);
    if (strcmp(action, "power-short") == 0) {
        /* Same as a case power button: off -> boot, on -> graceful shutdown. */
        r = manager_call(s, powered ? "StopUnit" : "StartUnit", ret_error, "ss", s->unit, "replace", 0);
    } else if (strcmp(action, "power-long") == 0) {
        /* Held power button: cut power immediately. */
        r = powered ? manager_call(s, "KillUnit", ret_error, "ssi", s->unit, "all", SIGKILL) : 0;
    } else if (strcmp(action, "reset") == 0) {
        r = powered ? manager_call(s, "RestartUnit", ret_error, "ss", s->unit, "replace", 0) : 0;
    } else {
        return sd_bus_error_setf(ret_error, SD_BUS_ERROR_INVALID_ARGS,
                                 "unsupported power action \"%s\"", action);
    }
    if (r < 0) {
        return r;
    }
    return sd_bus_reply_method_return(message, "");
}

static int method_capabilities(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    return sd_bus_reply_method_return(message, "s", "{\"api_major\":1,\"api_minor\":2,\"power\":true}");
}

static int method_state(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    (void)ret_error;
    return sd_bus_reply_method_return(message, "s", state_json(is_powered(userdata)));
}

static int method_get_settings(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    return sd_bus_reply_method_return(message, "s", "{}");
}

static int method_update_settings(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    (void)userdata;
    (void)ret_error;
    const char *ignored = NULL;
    int r = sd_bus_message_read(message, "s", &ignored);
    return r < 0 ? r : sd_bus_reply_method_return(message, "");
}

static const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("GetCapabilities", "", "s", method_capabilities, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("PowerAction", "s", "", method_action, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetPowerState", "", "s", method_state, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetSettings", "", "s", method_get_settings, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("UpdateSettings", "s", "", method_update_settings, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("PowerStateChanged", "s", 0),
    SD_BUS_VTABLE_END,
};

static void publish_state(struct service *s)
{
    bool powered = is_powered(s);

    if (s->last_powered == (int)powered) {
        return;
    }
    s->last_powered = (int)powered;
    sd_bus_emit_signal(s->bus, OBJECT_PATH, INTERFACE, "PowerStateChanged", "s", state_json(powered));
}

static int on_unit_changed(sd_bus_message *message, void *userdata, sd_bus_error *ret_error)
{
    (void)message;
    (void)ret_error;
    publish_state(userdata);
    return 0;
}

int main(void)
{
    struct service s = {.unit = DEFAULT_UNIT, .last_powered = -1};
    const char *unit = getenv("ONEKVM_SIM_UNIT");
    sd_bus_slot *slot = NULL;
    int r;

    if (unit != NULL && unit[0] != '\0') {
        s.unit = unit;
    }
    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);

    r = sd_bus_open_system(&s.bus);
    if (r < 0) {
        fprintf(stderr, "connect to system bus: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_add_object_vtable(s.bus, &slot, OBJECT_PATH, INTERFACE, kVtable, &s);
    if (r < 0) {
        fprintf(stderr, "register power object: %s\n", strerror(-r));
        return 1;
    }
    r = sd_bus_request_name(s.bus, BUS_NAME, 0);
    if (r < 0) {
        fprintf(stderr, "own %s: %s\n", BUS_NAME, strerror(-r));
        return 1;
    }
    (void)sd_bus_call_method(s.bus, SYSTEMD_BUS, SYSTEMD_PATH, SYSTEMD_MANAGER, "Subscribe", NULL,
                             NULL, "");
    if (unit_path(&s)) {
        char match[512];
        snprintf(match, sizeof(match),
                 "type='signal',sender='" SYSTEMD_BUS "',path='%s',"
                 "interface='org.freedesktop.DBus.Properties',member='PropertiesChanged'",
                 s.unit_path);
        r = sd_bus_add_match(s.bus, NULL, match, on_unit_changed, &s);
        if (r < 0) {
            fprintf(stderr, "watch %s: %s\n", s.unit, strerror(-r));
            return 1;
        }
    }
    publish_state(&s);

    while (!g_stop) {
        r = sd_bus_process(s.bus, NULL);
        if (r < 0) {
            fprintf(stderr, "bus: %s\n", strerror(-r));
            break;
        }
        if (r > 0) {
            continue;
        }
        r = sd_bus_wait(s.bus, 1000000);
        if (r < 0 && r != -EINTR) {
            break;
        }
        publish_state(&s);
    }
    sd_bus_slot_unref(slot);
    sd_bus_flush_close_unref(s.bus);
    return 0;
}
