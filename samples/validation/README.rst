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

Additional Tests
****************

The tests run by this sample are selected automatically from the devicetree
and Kconfig of the target board. Downstream boards that need tests beyond
those have two options.

Whichever option is chosen, each test reports its results through the
``VALIDATION_REPORT_*`` macros in ``<infuse/validation/core.h>``, and any new
subsystem names must be added to the OpenHTF server configuration file
(see ``samples/validation/scripts/examples``) for their results to be recorded.

Option 1: Custom Test Sequence
==============================

Copy this sample into the downstream repository and modify the test sequence
in ``src/main.c`` directly. Each test is a call to one of the driver-specific
validation functions in ``<infuse/validation/*.h>`` (for example
``infuse_validation_imu`` or ``infuse_validation_flash``), alongside any
downstream validation functions.

This gives complete control over which tests run, their arguments, ordering
and concurrency, at the cost of maintaining a copy of the test sequence that
will not receive future improvements made to this sample. The application must
still report a final ``SYS`` result through ``VALIDATION_REPORT_PASS`` or
``VALIDATION_REPORT_ERROR`` once all tests are complete, as the server uses it
to determine that the run has finished.

Use this option when the board needs a different test sequence, such as
skipping, reordering or reconfiguring the tests that this sample would select.

Option 2: Extend This Sample
============================

Create an application in the downstream repository that builds ``src/main.c``
from this sample, together with additional source files containing the extra
tests. The built-in tests continue to be selected from the board definition,
and improvements to this sample are picked up automatically.

``CMakeLists.txt``:

.. code-block:: cmake

   cmake_minimum_required(VERSION 3.20.0)

   if(NOT infuse IN_LIST SNIPPET)
     set(SNIPPET infuse ${SNIPPET} CACHE STRING "" FORCE)
   endif()

   find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
   project(validation_custom)

   set(INFUSE_VALIDATION_SAMPLE ${ZEPHYR_INFUSE_SDK_MODULE_DIR}/samples/validation)

   target_sources(app PRIVATE
     ${INFUSE_VALIDATION_SAMPLE}/src/main.c
     src/custom.c
   )
   target_include_directories(app PRIVATE ${INFUSE_VALIDATION_SAMPLE}/include)

``Kconfig``:

.. code-block:: kconfig

   # Application symbols and configdefaults go here. These are evaluated before
   # the sample defaults, and therefore take precedence over them.

   # Sources Kconfig.zephyr, which must not be sourced again
   source "$(ZEPHYR_INFUSE_SDK_MODULE_DIR)/samples/validation/Kconfig"

``prj.conf`` and ``sysbuild.conf`` cannot be referenced from the sample, as
their location is not known until after ``find_package(Zephyr)``. Copy both
files into the application and extend them as required.

The additional tests contribute to the final ``SYS`` result through the
functions declared in ``include/validation_sample.h``. Each test calls
``validation_sample_test_start`` as the first action of its thread, before
any blocking operation, and ``validation_sample_test_done`` with the test
result (0 for pass) once complete. Tests in their own threads run in
parallel with the built-in validators:

.. code-block:: c

   #include <zephyr/kernel.h>

   #include "validation_sample.h"

   static int custom_validator(void *a, void *b, void *c)
   {
           validation_sample_test_start();
           validation_sample_test_done(custom_validation_run());
           return 0;
   }

   K_THREAD_DEFINE(custom_thread, 2048, custom_validator, NULL, NULL, NULL, 5, 0, 0);

Use this option when the board needs everything this sample already tests,
plus some additional tests.

.. _OpenHTF: https://github.com/google/openhtf
