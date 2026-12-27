/**
 * @file modem.c
 * @brief Modem control (Go: system/modem.go)
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "modem.h"
#include "sysinfo.h"
#include "ofono.h"

/* 有效的网络模式 */
static const char *valid_modes[] = {"lte_only", "nr_5g_only", "nr_5g_lte_auto", "nsa_only", NULL};
static const char *valid_slots[] = {"slot1", "slot2", NULL};

int is_valid_network_mode(const char *mode) {
    if (!mode) return 0;
    for (int i = 0; valid_modes[i]; i++) {
        if (strcmp(mode, valid_modes[i]) == 0) return 1;
    }
    return 0;
}

int is_valid_slot(const char *slot) {
    if (!slot) return 0;
    for (int i = 0; valid_slots[i]; i++) {
        if (strcmp(slot, valid_slots[i]) == 0) return 1;
    }
    return 0;
}

int get_network_mode_code(const char *mode) {
    if (!mode) return -1;
    if (strcmp(mode, "lte_only") == 0) return MODE_LTE_ONLY;
    if (strcmp(mode, "nr_5g_only") == 0) return MODE_NR_5G_ONLY;
    if (strcmp(mode, "nr_5g_lte_auto") == 0) return MODE_NR_5G_LTE_AUTO;
    if (strcmp(mode, "nsa_only") == 0) return MODE_NSA_ONLY;
    return -1;
}

int set_network_mode(const char *mode) {
    return set_network_mode_for_slot(mode, NULL);
}

int set_network_mode_for_slot(const char *mode, const char *slot) {
    char ril_path[32];
    char current_slot[16];
    int mode_code;

    if (!is_valid_network_mode(mode)) return -1;
    mode_code = get_network_mode_code(mode);
    if (mode_code < 0) return -1;

    /*
     * RM500U-CN has one oFono modem (/ril_0) shared by both physical SIM
     * slots. A slot-specific request is valid only for the currently
     * selected SIM; /ril_1 does not exist on this device.
     */
    if (get_current_slot(current_slot, ril_path) != 0) return -1;
    if (slot && *slot && (!is_valid_slot(slot) || strcmp(slot, current_slot) != 0))
        return -1;

    if (ofono_network_set_mode_sync("/ril_0", mode_code, OFONO_TIMEOUT_MS) != 0) {
        /* Fall back to the vendor AT network-mode command. */
        extern int execute_at(const char *command, char **result);
        int sptest = -1;
        if (strcmp(mode, "lte_only") == 0) sptest = 24;
        else if (strcmp(mode, "nr_5g_only") == 0) sptest = 131;
        else if (strcmp(mode, "nr_5g_lte_auto") == 0) sptest = 152;
        else if (strcmp(mode, "nsa_only") == 0) sptest = 128;

        if (sptest < 0) return -1;
        char cmd[64];
        char *at_res = NULL;
        snprintf(cmd, sizeof(cmd), "AT+SPTESTMODE=%d,%d", sptest, sptest);
        int rc = execute_at(cmd, &at_res);
        int ok = (rc == 0 && at_res && strstr(at_res, "ERROR") == NULL);
        if (at_res) g_free(at_res);
        return ok ? 0 : -1;
    }

    return 0;
}

extern int execute_at(const char *command, char **result);

static int send_sim_slot_at(const char *command) {
    char *response = NULL;
    int rc = execute_at(command, &response);
    int ok = (rc == 0 && response && strstr(response, "ERROR") == NULL &&
              strstr(response, "OK") != NULL);
    if (response) g_free(response);
    return ok ? 0 : -1;
}

/* Call the vendor-registered oFono SimRefresh method on the sole modem. */
static int refresh_sim_state(void) {
    GError *error = NULL;
    GDBusConnection *connection =
        g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &error);
    if (!connection) {
        if (error) g_error_free(error);
        return -1;
    }

    GVariant *result = g_dbus_connection_call_sync(
        connection, "org.ofono", "/ril_0", "org.ofono.SimManager",
        "SimRefresh", NULL, NULL, G_DBUS_CALL_FLAGS_NONE,
        OFONO_TIMEOUT_MS, NULL, &error);
    int ok = result != NULL;
    if (result) g_variant_unref(result);
    if (error) g_error_free(error);
    g_object_unref(connection);
    return ok ? 0 : -1;
}

int switch_slot(const char *slot) {
    char current_slot[16], ril_path[32];
    char verify_slot[16] = "unknown", verify_path[32] = "unknown";
    const char *config_command;
    int radio_suspended = 0;

    if (!is_valid_slot(slot)) return -1;
    if (get_current_slot(current_slot, ril_path) != 0) return -1;

    /* Nothing to do when the requested physical slot is already active. */
    if (strcmp(current_slot, slot) == 0) return 0;

    /*
     * Reproduce the RM500U vendor sequence:
     * SFUN=3 -> SimRefresh -> wait -> SPCONFIGSIMSLOT=<mode>
     * -> SFUN=2 -> SimRefresh -> query and verify.
     */
    if (send_sim_slot_at("AT+SFUN=3") != 0) return -1;
    radio_suspended = 1;

    if (refresh_sim_state() != 0) goto failed;
    g_usleep(2 * G_USEC_PER_SEC);

    config_command = (strcmp(slot, "slot1") == 0)
        ? "AT+SPCONFIGSIMSLOT=66051"
        : "AT+SPCONFIGSIMSLOT=16777731";
    if (send_sim_slot_at(config_command) != 0) goto failed;

    if (send_sim_slot_at("AT+SFUN=2") != 0) goto failed;
    radio_suspended = 0;

    if (refresh_sim_state() != 0) return -1;
    g_usleep(500 * 1000);

    if (get_current_slot(verify_slot, verify_path) != 0 ||
        strcmp(verify_slot, slot) != 0) {
        printf("[Modem] SIM slot verification failed: requested=%s, actual=%s\n",
               slot, verify_slot);
        return -1;
    }

    if (ofono_is_data_monitor_running()) {
        printf("[Modem] SIM slot switched; restarting data monitor...\n");
        ofono_stop_data_monitor();
        ofono_start_data_monitor();
    }

    return 0;

failed:
    /* Always attempt to bring the radio back online after a partial failure. */
    if (radio_suspended) send_sim_slot_at("AT+SFUN=2");
    return -1;
}
