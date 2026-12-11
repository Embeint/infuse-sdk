# Infuse-IoT accelerator integration for the TF-M crypto partition
#
# Copyright (c) 2026 Embeint Holdings Pty Ltd
# SPDX-License-Identifier: FSL-1.1-ALv2
#
# Included from the Zephyr TF-M Nordic platform (NRF_TFM_CRYPTO_EXTRA_CMAKE) after the crypto
# partition targets have been created. TF-PSA-Crypto uses the Infuse-IoT dispatch layer
# (TF_PSA_CRYPTO_DISPATCH_DIR), which calls the external integration hooks implemented by
# nrf_accelerator.c. All INFUSE_TFM_* variables are provided by lib/crypto/tf-psa-crypto/CMakeLists.txt.

if(NOT TARGET nrf_cc3xx_platform)
  message(FATAL_ERROR "Infuse-IoT TF-M accelerators require the CC3XX platform library")
endif()

add_library(infuse_nrf_oberon STATIC IMPORTED)
set_target_properties(infuse_nrf_oberon PROPERTIES IMPORTED_LOCATION ${INFUSE_TFM_OBERON_LIB})
target_include_directories(infuse_nrf_oberon INTERFACE ${INFUSE_TFM_OBERON_BASE}/include)

add_library(infuse_nrf_cc3xx_core STATIC IMPORTED)
set_target_properties(infuse_nrf_cc3xx_core PROPERTIES IMPORTED_LOCATION ${INFUSE_TFM_CC3XX_CORE_LIB})
target_link_libraries(infuse_nrf_cc3xx_core INTERFACE nrf_cc3xx_platform)

add_library(infuse_nrf_cc3xx_psa STATIC IMPORTED)
set_target_properties(infuse_nrf_cc3xx_psa PROPERTIES IMPORTED_LOCATION ${INFUSE_TFM_CC3XX_PSA_LIB})
target_link_libraries(infuse_nrf_cc3xx_psa INTERFACE infuse_nrf_cc3xx_core nrf_cc3xx_platform)

# The external integration changes the layout of the driver contexts, which must be consistent
# for every user of the PSA headers in the secure image.
target_compile_definitions(crypto_service_tfpsacrypto_config
  INTERFACE
    PSA_CRYPTO_DRIVER_EXTERNAL_INTEGRATION
)
target_include_directories(crypto_service_tfpsacrypto_config
  INTERFACE
    ${INFUSE_TFM_ACCEL_DIR}/include
    ${INFUSE_TFM_OBERON_BASE}/include
)

target_sources(crypto_service_tfpsacrypto
  PRIVATE
    ${INFUSE_TFM_ACCEL_DIR}/nrf_accelerator.c
    ${INFUSE_TFM_ACCEL_DIR}/cc3xx_chachapoly.c
)
set_source_files_properties(${INFUSE_TFM_ACCEL_DIR}/nrf_accelerator.c
  TARGET_DIRECTORY crypto_service_tfpsacrypto
  PROPERTIES
    COMPILE_DEFINITIONS "CONFIG_TF_PSA_CRYPTO_CC3XX_CHACHA20_POLY1305=1"
)
set_source_files_properties(${INFUSE_TFM_ACCEL_DIR}/cc3xx_chachapoly.c
  TARGET_DIRECTORY crypto_service_tfpsacrypto
  PROPERTIES
    INCLUDE_DIRECTORIES ${INFUSE_TFM_CC3XX_BASE}/include
    COMPILE_DEFINITIONS
      "CC3XX_DMA_RAM_START=${INFUSE_TFM_CC3XX_RAM_START};CC3XX_DMA_RAM_SIZE=${INFUSE_TFM_CC3XX_RAM_SIZE}"
)

target_link_libraries(crypto_service_tfpsacrypto
  PRIVATE
    infuse_nrf_cc3xx_psa
    infuse_nrf_oberon
)
