# SPDX-License-Identifier: MIT

if(CONFIG_CODEKEEB_BATTERY_NRF_VDDH_CURVE)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE src/battery_nrf_vddh_curve.c)
endif()

if(CONFIG_ZMK_RGB_FX)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE
    src/color.c
    src/rgb_fx.c
    src/behaviors/behavior_rgb_fx.c
    src/fx/control_group.c
    src/fx/ripple.c
    src/fx/sparkle.c
    src/fx/linear_gradient.c
    src/fx/solid.c
    src/fx/matrix.c
    src/fx/heatmap.c
    src/fx/layer_color.c
    src/fx/key_colors.c)
endif()

if(CONFIG_ZMK_BEHAVIOR_DYNAMIC_MACRO)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE src/behaviors/behavior_dynamic_macro.c)
endif()

if(CONFIG_ZMK_BEHAVIOR_MOUSE_WHEEL)
  target_sources(app PRIVATE src/behaviors/behavior_mouse_wheel.c)
endif()

if(CONFIG_ZMK_SENSOR_ROTATE_DYNAMIC)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE src/behaviors/behavior_sensor_rotate_dynamic.c)
endif()

# The Studio RPC handlers only make sense where Studio itself runs;
# ZMK_SENSOR_ROTATE_DYNAMIC is already central-only (see Kconfig), and
# Studio in this repo only ever builds on the central too.
if(CONFIG_ZMK_SENSOR_ROTATE_DYNAMIC AND CONFIG_ZMK_STUDIO)
  target_sources(app PRIVATE src/studio/sensor_binding_subsystem.c)
endif()

if(CONFIG_ZMK_BEHAVIOR_DYNAMIC_MACRO AND CONFIG_ZMK_STUDIO)
  target_sources(app PRIVATE src/studio/macro_subsystem.c)
endif()

# Lighting over RPC (RGB + OLED animation). Studio only runs on the
# central, and the handlers compile out on their own when the board has
# no RGB or no OLED module, so CONFIG_ZMK_STUDIO is the only gate needed.
if(CONFIG_ZMK_STUDIO)
  target_sources(app PRIVATE src/studio/lighting_subsystem.c)
endif()

# Deep sleep con plazo en flash. Se compila en las dos mitades.
if(CONFIG_CODEKEEB_SLEEP)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE src/codekeeb_sleep.c)
endif()

if(CONFIG_ZMK_BEHAVIOR_SLEEP_CFG)
  target_include_directories(app PRIVATE include)
  target_sources(app PRIVATE src/behaviors/behavior_sleep_cfg.c)
endif()

# Notices on the right screen (BT profile, BT clear, USB/BLE, Caps Lock,
# Studio). Each half compiles its own side and drops the other.
if(CONFIG_ZMK_DISPLAY)
  target_sources(app PRIVATE src/oled_notify.c)
endif()

# Diagnostics, bootloader and key tester over RPC (web configurator).
if(CONFIG_ZMK_STUDIO)
  target_sources(app PRIVATE src/studio/diag_subsystem.c)
endif()

# The customer's own picture for the right screen (web configurator).
if(CONFIG_ZMK_STUDIO AND CONFIG_NICE_OLED_WIDGET_ANIMATION_PERIPHERAL_SELECTABLE)
  target_sources(app PRIVATE src/studio/oled_subsystem.c)
  if(CONFIG_ZMK_RGB_FX)
    target_sources(app PRIVATE src/studio/color_subsystem.c)
  endif()
endif()
