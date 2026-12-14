# Nordic CRACEN Isolated Key Generator

set(cracen_dir ${ZEPHYR_NRF_MODULE_DIR}/subsys/nrf_security/src/drivers/cracen)

zephyr_library_named(infuse_cracen_ikg)
zephyr_library_sources(cracen_ikg.c)
# Register definitions and microcode exported from the nRF Connect SDK
zephyr_library_include_directories(
  ${cracen_dir}/silexpk/target/hw
  ${cracen_dir}/common/src/cracen/hardware
)
