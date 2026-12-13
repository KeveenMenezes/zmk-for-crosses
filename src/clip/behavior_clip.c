/*
 * &clip_pull, &clip_b64, &clip_type, &clip_send, &clip_clear: zero-parameter behaviors that start
 * a clipboard bridge action (clip.c) on press. Central only: the buffer and Raw HID live there.
 *
 * SPDX-License-Identifier: MIT
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>

#include <drivers/behavior.h>
#include <zmk/behavior.h>

#include "clip.h"

struct behavior_clip_config {
    enum zmk_clip_action action;
};

static int on_keymap_binding_pressed(struct zmk_behavior_binding *binding,
                                     struct zmk_behavior_binding_event event) {
    const struct device *dev = zmk_behavior_get_binding(binding->behavior_dev);
    const struct behavior_clip_config *cfg = dev->config;

    zmk_clip_action(cfg->action);
    return ZMK_BEHAVIOR_OPAQUE;
}

static int on_keymap_binding_released(struct zmk_behavior_binding *binding,
                                      struct zmk_behavior_binding_event event) {
    return ZMK_BEHAVIOR_OPAQUE;
}

static const struct behavior_driver_api behavior_clip_driver_api = {
    .binding_pressed = on_keymap_binding_pressed,
    .binding_released = on_keymap_binding_released,
    .locality = BEHAVIOR_LOCALITY_CENTRAL,
#if IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
    .get_parameter_metadata = zmk_behavior_get_empty_param_metadata,
#endif // IS_ENABLED(CONFIG_ZMK_BEHAVIOR_METADATA)
};

#define CLIP_CFG_NAME(node_id) _CONCAT(behavior_clip_config_, DT_DEP_ORD(node_id))

#define CLIP_BEHAVIOR(node_id, act)                                                                \
    static const struct behavior_clip_config CLIP_CFG_NAME(node_id) = {.action = act};             \
    BEHAVIOR_DT_DEFINE(node_id, NULL, NULL, NULL, &CLIP_CFG_NAME(node_id), POST_KERNEL,            \
                       CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &behavior_clip_driver_api);

DT_FOREACH_STATUS_OKAY_VARGS(zmk_behavior_clip_pull, CLIP_BEHAVIOR, ZMK_CLIP_PULL)
DT_FOREACH_STATUS_OKAY_VARGS(zmk_behavior_clip_b64, CLIP_BEHAVIOR, ZMK_CLIP_B64)
DT_FOREACH_STATUS_OKAY_VARGS(zmk_behavior_clip_type, CLIP_BEHAVIOR, ZMK_CLIP_TYPE)
DT_FOREACH_STATUS_OKAY_VARGS(zmk_behavior_clip_send, CLIP_BEHAVIOR, ZMK_CLIP_SEND)
DT_FOREACH_STATUS_OKAY_VARGS(zmk_behavior_clip_clear, CLIP_BEHAVIOR, ZMK_CLIP_CLEAR)
