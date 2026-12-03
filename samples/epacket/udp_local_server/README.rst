.. _embedded_sample_epacket_udp_local_server:

ePacket UDP Local Server
########################

Connects a ``native_sim`` device to an ePacket UDP server running on the local machine,
using a custom "cloud" public key instead of the hosted Infuse-IoT cloud key.

The sample currently uses the task runner to send a ``TDF_ANNOUNCE_V2`` packet to the
server every 5 seconds.

Networking
**********

The ``native_sim`` networking stack is bypassed with native offloaded sockets
(:kconfig:option:`CONFIG_NET_NATIVE_OFFLOADED_SOCKETS`), so packets are sent through the
host's own sockets.

Cloud configuration
*******************

``cloud_config.yaml`` is set through :kconfig:option:`CONFIG_INFUSE_SECURITY_CLOUD_CONFIG_FILE`
and contains:

* The X25519 public key that the device uses to derive its device key. The matching private
  key is in ``cloud_private_key.pem``, so that the local server can derive the same device key
  and decrypt packets.
* The server endpoint, ``127.0.0.1:3001``.

.. warning::

   The private key is published in this repository and provides no security. Use it
   only for local testing.

Building and running
********************

.. code-block:: bash

   west build -b native_sim infuse-sdk/samples/epacket/udp_local_server
   west build -t run

Each run is an independent device, so multiple instances can run at the same time:

* The simulated flash is kept in RAM and the entropy source is randomly seeded
  (``-flash_in_ram -seed-random``, set through
  :kconfig:option:`CONFIG_NATIVE_EXTRA_CMDLINE_ARGS`), so each run boots with erased flash and
  generates a unique device key. To persist state across runs, build with
  ``CONFIG_NATIVE_EXTRA_CMDLINE_ARGS=""`` and run with ``-flash=<path>``.
* The device ID is randomised on boot (:kconfig:option:`CONFIG_INFUSE_POSIX_RANDOM_DEVICE_ID`),
  in the range ``0x01000000`` to ``0x01FFFFFF``. The ID is printed at boot. A fixed ID can be
  provided instead with ``-infuse_id=<id>``.
* The UDP socket is bound to an ephemeral local port
  (:kconfig:option:`CONFIG_EPACKET_INTERFACE_UDP_LOCAL_PORT` set to 0), instead of the default
  port 6200.

RGB LED
*******

The devicetree overlay adds an emulated RGB LED (``embeint,led-native-sim``) on the
``rgb-led`` alias. Every TDF packet requests an acknowledgment from the server
(:kconfig:option:`CONFIG_EPACKET_INTERFACE_UDP_DETECT_UNACKNOWLEDGED`), and the LED blinks for
200 ms with the result: green if the server acknowledged the packet, red if the packet could
not be sent or no acknowledgment arrived within 250 ms. Every LED change is printed to stdout
as a machine-readable line:

.. code-block:: none

   @LED rgb-led 0 0 255 0

Flashing is controlled by the application state ``128`` (``APP_STATE_LED_FLASH``), which is set
on boot. It can be cleared, set, or set for a limited time with the ``infuse_states_update`` RPC:

.. code-block:: bash

   infuse rpc --id <device ID> infuse_states_update --state 128 --clear
   infuse rpc --id <device ID> infuse_states_update --state 128 --set
   infuse rpc --id <device ID> infuse_states_update --state 128 --timeout 30

Acknowledgments are requested regardless of the state, so failed packets are still logged
while flashing is disabled.

LED grid
********

``infuse-sdk/scripts/led_grid/led_grid.py`` runs multiple instances of the sample at once, each
with a fixed device ID, and displays their LEDs in a grid. This allows a demo built around a grid
of devices to be exercised without hardware:

.. code-block:: bash

   infuse gateway_udp --key infuse-sdk/samples/epacket/udp_local_server/cloud_private_key.pem
   python3 infuse-sdk/scripts/led_grid/led_grid.py \
      --exe build/zephyr/zephyr.exe --rows 4 --cols 4

Instance ``n`` (counting row by row from the top left) uses device ID ``--base-id + n``
(``0x01000000`` by default). The console output of each instance is written to
``--log-dir``. Closing the window terminates all instances.

Alternatively, ``--layout`` takes a layout file mapping device IDs to grid positions (see
``infuse-sdk/scripts/led_grid/led_layout.py``). The same file can describe a grid of real devices,
allowing control scripts to address devices by position in both cases.

Local server
************

The ``gateway_udp`` tool from the Infuse-IoT python tools runs a local server for the sample.
It derives the device key from ``cloud_private_key.pem``, and exposes the device to other
tools (e.g. ``infuse rpc``, ``infuse tdf_list``) in the same way as ``infuse gateway``:

.. code-block:: bash

   infuse gateway_udp --key infuse-sdk/samples/epacket/udp_local_server/cloud_private_key.pem
   infuse rpc --id <device ID> application_info

Devices connect to the server directly, so there is no local gateway device and requests for
``--gateway`` are rejected.

The ``heap_stats`` RPC reports the system heap. The ``thread_stats`` RPC is not available, as
the Zephyr thread analyzer it depends on is not supported on the POSIX architecture.
