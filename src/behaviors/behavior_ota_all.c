/*
 * Reboot every half of a split keyboard, e.g. into the bootloader's Bluetooth OTA mode, from one key.
 *
 * ZMK's &sys_reset/&bootloader run only on the half where the key was pressed (event-source locality).
 * This behavior has global locality: the central sends the press to every peripheral and then runs it
 * itself (zmk_behavior_invoke_binding in app/src/behavior.c). That send is queued, so the central waits
 * delay-ms before rebooting instead of dropping the link first; a peripheral reboots right away.
 *
 * SPDX-License-Identifier: MIT
 */

#define DT_DRV_COMPAT zmk_behavior_ota_all

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/logging/log.h>

#include <drivers/behavior.h>

#include <zmk/behavior.h>

LOG_MODULE_DECLARE(zmk, CONFIG_ZMK_LOG_LEVEL);

#if DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT)

struct behavior_ota_all_config {
    int type;
    int delay_ms;
};

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
static int pending_type;

static void reboot_work_handler(struct k_work *work) { sys_reboot(pending_type); }

static K_WORK_DELAYABLE_DEFINE(reboot_work, reboot_work_handler);
#endif

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_ota_all_config *cfg = dev->config;

#if IS_ENABLED(CONFIG_ZMK_SPLIT_ROLE_CENTRAL)
    pending_type = cfg->type;
    k_work_reschedule(&reboot_work, K_MSEC(cfg->delay_ms));
#else
    sys_reboot(cfg->type);
#endif
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_ota_all_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
    .locality = BEHAVIOR_LOCALITY_GLOBAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

#define OTA_ALL_INST(n)                                                                            \
    static const struct behavior_ota_all_config behavior_ota_all_config_##n = {                    \
        .type = DT_INST_PROP(n, type),                                                             \
        .delay_ms = DT_INST_PROP(n, delay_ms),                                                     \
    };                                                                                             \
    BEHAVIOR_DT_INST_DEFINE(n, NULL, NULL, NULL, &behavior_ota_all_config_##n, POST_KERNEL,        \
                            CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_ota_all_driver_api);

DT_INST_FOREACH_STATUS_OKAY(OTA_ALL_INST)

#endif /* DT_HAS_COMPAT_STATUS_OKAY(DT_DRV_COMPAT) */
