target_sources_ifdef(CONFIG_ZMK_BEHAVIOR_OTA_ALL app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/behaviors/behavior_ota_all.c)

# Clipboard bridge: central only, needs zmk-raw-hid (CONFIG_RAW_HID from the raw_hid_adapter shield)
target_sources_ifdef(CONFIG_ZMK_CLIP app PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/clip/clip.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/clip/behavior_clip.c)
