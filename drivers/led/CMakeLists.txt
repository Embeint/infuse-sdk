# SPDX-License-Identifier: Apache-2.0

zephyr_library_amend()

zephyr_library_sources_ifdef(CONFIG_LP581X lp581x.c)
zephyr_library_sources_ifdef(CONFIG_LED_NATIVE_SIM led_native_sim.c)
