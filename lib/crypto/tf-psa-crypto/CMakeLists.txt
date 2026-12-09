# tf-psa-crypto integration

if(CONFIG_TF_PSA_CRYPTO_CC3XX_CHACHA20_POLY1305)
  # nrfxlib PSA cipher driver for the CryptoCell (the platform library provides the mutex and
  # low level hardware access)
  include(${ZEPHYR_NRFXLIB_MODULE_DIR}/common.cmake)
  if(CONFIG_SOC_SERIES_NRF53)
    set(cc3xx_arch cc312)
  else()
    set(cc3xx_arch cc310)
  endif()
  set(cc3xx_base ${ZEPHYR_NRFXLIB_MODULE_DIR}/crypto/nrf_${cc3xx_arch}_mbedcrypto)
  nrfxlib_calculate_lib_path(cc3xx_lib_dir BASE_DIR ${cc3xx_base} SOFT_FLOAT_FALLBACK)
  # nrfxlib only ships a single library version
  file(GLOB cc3xx_psa_lib ${cc3xx_lib_dir}/no-interrupts/libnrf_${cc3xx_arch}_psa_crypto_*.a)
  file(GLOB cc3xx_core_lib ${cc3xx_lib_dir}/no-interrupts/libnrf_${cc3xx_arch}_core_*.a)
  list(LENGTH cc3xx_psa_lib num_psa_lib)
  list(LENGTH cc3xx_core_lib num_core_lib)
  if(NOT num_psa_lib EQUAL 1 OR NOT num_core_lib EQUAL 1)
    message(FATAL_ERROR "Expected a single nrf_${cc3xx_arch}_mbedcrypto library in ${cc3xx_lib_dir}")
  endif()
endif()

if(CONFIG_TF_PSA_CRYPTO_NRF_ACCELERATOR)
  # Inject the "psa_external_integration_primitives.h" header
  add_library(nrf_accel INTERFACE)
  target_include_directories(nrf_accel INTERFACE ${CMAKE_CURRENT_LIST_DIR}/include)
  target_link_libraries(zephyr_interface INTERFACE nrf_accel)
  # Actual integration
  infuse_sources(nrf_accelerator.c)
  infuse_sources_ifdef(CONFIG_TF_PSA_CRYPTO_CRACEN_CHACHA20_POLY1305 cracen_chachapoly.c)
  infuse_sources_ifdef(CONFIG_TF_PSA_CRYPTO_CRACEN_HASH cracen_hash.c)
  infuse_sources_ifdef(CONFIG_TF_PSA_CRYPTO_CRACEN_SHA2 cracen_sha2.c)
  infuse_sources_ifdef(CONFIG_TF_PSA_CRYPTO_CRACEN_SHA3 cracen_sha3.c)
  if(CONFIG_TF_PSA_CRYPTO_CRACEN_CHACHA20_POLY1305 OR CONFIG_TF_PSA_CRYPTO_CRACEN_HASH)
    infuse_sources(cracen_cm.c)
  endif()
  if(CONFIG_TF_PSA_CRYPTO_CC3XX_CHACHA20_POLY1305)
    # Static libraries are order dependent, the PSA driver depends on the core library
    target_link_libraries(infuse PRIVATE ${cc3xx_psa_lib} ${cc3xx_core_lib} nrf_cc3xx_platform)
    # Only the CryptoCell source needs the driver headers
    set_source_files_properties(cc3xx_chachapoly.c
      TARGET_DIRECTORY infuse
      PROPERTIES INCLUDE_DIRECTORIES ${cc3xx_base}/include
    )
    infuse_sources(cc3xx_chachapoly.c)
  endif()
endif()

if(CONFIG_BUILD_WITH_TFM AND CONFIG_TF_PSA_CRYPTO_CC3XX_CHACHA20_POLY1305)
  # Build the accelerators into the TF-M crypto partition (see tfm/crypto_partition.cmake)
  set(oberon_base ${ZEPHYR_NRFXLIB_MODULE_DIR}/crypto/nrf_oberon)
  nrfxlib_calculate_lib_path(oberon_lib_dir BASE_DIR ${oberon_base} SOFT_FLOAT_FALLBACK)
  file(GLOB oberon_lib ${oberon_lib_dir}/liboberon_*.a)
  list(LENGTH oberon_lib num_oberon_lib)
  if(NOT num_oberon_lib EQUAL 1)
    message(FATAL_ERROR "Expected a single nrf_oberon library in ${oberon_lib_dir}")
  endif()

  # The CryptoCell DMA can access all RAM (secure and non-secure)
  dt_nodelabel(sram_path NODELABEL "sram0" REQUIRED)
  dt_reg_addr(sram_addr PATH ${sram_path})
  dt_reg_size(sram_size PATH ${sram_path})

  set_property(TARGET zephyr_property_target
    APPEND PROPERTY TFM_CMAKE_OPTIONS
    -DTF_PSA_CRYPTO_DISPATCH_DIR=${CMAKE_CURRENT_LIST_DIR}/dispatch
    -DNRF_TFM_CRYPTO_EXTRA_CMAKE=${CMAKE_CURRENT_LIST_DIR}/tfm/crypto_partition.cmake
    -DINFUSE_TFM_ACCEL_DIR=${CMAKE_CURRENT_LIST_DIR}
    -DINFUSE_TFM_OBERON_BASE=${oberon_base}
    -DINFUSE_TFM_OBERON_LIB=${oberon_lib}
    -DINFUSE_TFM_CC3XX_BASE=${cc3xx_base}
    -DINFUSE_TFM_CC3XX_PSA_LIB=${cc3xx_psa_lib}
    -DINFUSE_TFM_CC3XX_CORE_LIB=${cc3xx_core_lib}
    -DINFUSE_TFM_CC3XX_RAM_START=${sram_addr}
    -DINFUSE_TFM_CC3XX_RAM_SIZE=${sram_size}
  )
endif()
