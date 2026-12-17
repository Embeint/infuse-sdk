.. _embedded_sample_validation:

Validation
##########

Sample application that performs automated hardware testing of a device.

Production Testing
******************

The validation sample includes a sample server for use in an assembly
environment, based on Google's `OpenHTF`_.

In addition to ensuring all hardware tests from the validation application
pass, the server also handles automated provisioning, multiple SoCs, and
final image flashing.

Sample configurations for the ``nrf54L15DK``, ``nRF9161DK`` and ``Tauro``
board are available under ``samples/validation/examples``.

.. _OpenHTF: https://github.com/google/openhtf

Downstream validation tests
***************************

Applications and Zephyr modules can include ``<infuse/validation/registry.h>``
and register callbacks without changing this sample's source::

   static int validate_custom_device(void)
   {
       /* Report measurements through the macros in validation/core.h. */
       return 0; /* nonzero means failure */
   }

   INFUSE_VALIDATION_TEST_DEFINE(custom_device,
                                INFUSE_VALIDATION_AFTER_BUILTIN,
                                validate_custom_device);

Compile the source through the downstream module's CMake/Kconfig files.
``CONFIG_INFUSE_VALIDATION`` supplies the registry and its linker section.
No registration calls or additional main function are required. Empty
registries are supported.

``INFUSE_VALIDATION_PREPARE`` callbacks run in APPLICATION initialization,
after device initialization and before the sample's static validation threads
start. Use these for board setup required by the built-in tests. Preparation
callbacks are counted as tests, including failures.

``INFUSE_VALIDATION_AFTER_BUILTIN`` callbacks run serially in the main thread
after all built-in validators finish. Both phases permit blocking operations.
There is no guaranteed callback order within a phase: callbacks must manage
their own prerequisites and cleanup. Each callback should complete in bounded
time. A failure is reported and counted, and subsequent callbacks still run.
Registered results contribute to the sample's single final SYS summary.
