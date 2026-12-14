.. _embedded_sample_nordic_cracen_identity_provision:

CRACEN Identity Provisioning
############################

Provisioning image for the CRACEN Isolated Key Generator (IKG) identity key on nRF54L SoCs.

On boot the image provisions the IKG seed into the KMU if it is not already present, then writes the
identity public key to a result block at the start of RAM (``0x20000000`` on every nRF54L SoC).
The provisioning host reads the result over SWD before the release image is programmed.

To prove that the device holds the private key, the image then waits for the host to write a
16 byte challenge into the result block, and signs it with the identity key:

.. code-block:: none

   ECDSA-P256(SHA-256("infuse-ikg-provision-v1" || hardware_id[16] || challenge[16]))

``hardware_id`` is the value returned by ``hwinfo_get_device_id()``, zero padded, as also reported
by the ``security_state`` RPC. The prefix ensures that the signature cannot be valid in any other
context. This proves possession of the key by the device on the other end of the SWD connection,
not that the key is held in the IKG; the provisioning host must still be trusted.

The seed persists across reprogramming that only erases the ranges touched by firmware, but is
erased by ``nrfutil device recover``, after which the device has a new identity.

Reading the identity
********************

``read_identity.py`` programs the image, resets the device, has it sign a challenge (random, or
provided with ``--challenge``), verifies the signature and prints the result as JSON:

.. code-block:: bash

   west build -b nrf54l15dk/nrf54l15/cpuapp infuse-sdk/samples/nordic/cracen_identity_provision
   python3 infuse-sdk/samples/nordic/cracen_identity_provision/read_identity.py build/cracen_identity_provision/zephyr/zephyr.hex
