.. _device_identity_api:

Device Identity
###############

Infuse-IoT devices prove their identity to Infuse cloud in the challenge
response of the ``security_state`` RPC, as described in the
:ref:`device authenticity <platform-security-model-device-authenticity>` section
of the :ref:`platform-security-model`. This page describes the identity
providers that generate those challenge responses, and how they are enabled.

The ``security_state`` RPC tries each enabled provider in order, and responds
with the first that succeeds:

#. A :ref:`hardware identity key <device_identity_hardware_key>`, if
   :kconfig:option:`CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY` is
   enabled and the device has a provisioned key.
#. The :ref:`nRF91x1 modem attestation token <device_identity_nrf91_modem>`, if
   :kconfig:option:`CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY` is
   enabled.
#. The encrypted hardware ID, which is always available.

.. note::

    The identity providers and hardware identity key backends on this page are
    not an exhaustive list. Support for new identity sources will continue to
    be added as they become available on supported hardware.

.. note::

    :kconfig:option:`CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_IDENTITY_KEY` and
    :kconfig:option:`CONFIG_INFUSE_RPC_OPTION_SECURITY_STATE_NRF_IDENTITY` are
    temporary options. They will be removed, and the behaviour enabled
    unconditionally, once Infuse cloud validates both response types.

.. _device_identity_hardware_key:

Hardware Identity Keys
**********************

A hardware identity key is an ECDSA secp256r1 key pair that is bound to the
device hardware and survives firmware updates. The key is accessed through
:c:func:`identity_key_public_key` and :c:func:`identity_key_sign_hash`, which
are implemented by one of the backends below. Backends select
:kconfig:option:`CONFIG_CRYPTO_IDENTITY_KEY`.

The identity public key must be recorded when the device is provisioned, as
Infuse cloud verifies signatures against the recorded value. The
``security_public_keys`` RPC also reports the identity public key, as the
``IDENTITY_ECDSA_P256_X`` and ``IDENTITY_ECDSA_P256_Y`` entries, but the cloud
does not trust a key reported this way. On nRF54L devices the
:ref:`embedded_sample_nordic_cracen_identity_provision` sample creates the
identity key during manufacturing, by provisioning the IKG seed into the KMU,
and outputs the identity public key. It also signs a challenge from the
provisioning host to prove that the device holds the private key.

The strength of the identity depends on how well the hardware protects the
private key:

.. list-table::
   :header-rows: 1

   * - Backend
     - Private key protection
     - Limitations
   * - nRF54L CRACEN Isolated Key Generator
       (:kconfig:option:`CONFIG_CRYPTO_CRACEN_IKG`)
     - Derived inside CRACEN from a seed held in the KMU, never accessible to
       the CPU
     - Erasing the KMU (``nrfutil device recover``) generates a new identity,
       which must be provisioned again
   * - Silicon Labs Secure Engine attestation key
       (:kconfig:option:`CONFIG_CRYPTO_SILABS_SE_IDENTITY`)
     - Generated in the factory and held by the Secure Engine, never
       accessible to the CPU. The public key is certified by the device
       certificate
     - Secure Vault High devices only
   * - STM32U5 derived hardware unique key
       (:kconfig:option:`CONFIG_CRYPTO_STM32_DHUK_IDENTITY`)
     - Derived from the SAES derived hardware unique key (DHUK), which cannot
       be read. The derived private key is held in RAM while signing
     - Any code running on the device can derive the key, as can a debugger
       unless RDP is at level 2. Devices without the SAES peripheral have no
       identity key. Not available in TF-M builds, where the SAES peripheral
       belongs to the secure image

STM32U5
=======

The STM32U5 identity key is weaker than the keys held by dedicated hardware, but
still stronger than the hardware ID. It is enabled by default on devices with
the SAES peripheral in applications with the ``security_public_keys`` RPC.

The key is unchanged by an RDP regression. The DHUK depends on the TrustZone
security and privilege state, so moving the application to a different state
changes the identity key, which must then be provisioned again.

.. _device_identity_nrf91_modem:

nRF91x1 Modem Attestation
*************************

nRF91x1 devices do not expose an identity key to the application. Instead the
modem signs an attestation token (``AT%ATTESTTOKEN``) with its factory
provisioned identity key, which Infuse cloud validates through the
`nRF Cloud Attestation API`_. The token nonce is the first 16 bytes of the
SHA-256 hash of the security state being reported. Support is limited to the
nRF9131, nRF9151 and nRF9161, as nRF9160 support for the challenge is
unconfirmed.

The token is sent in one of two formats:

* **Compact**: Tokens that follow the fixed layout of current modem firmware.
  Only the device UUID, device type, modem firmware UUID and signature are sent,
  and Infuse cloud rebuilds the original token from them. The nonce is not
  sent, as the cloud recomputes it from the security state.
* **Full**: Tokens with any other layout are sent unchanged.

The device sends the encrypted hardware ID instead if the modem is not
available for AT commands, returns an error, or returns a token with the fixed
layout but a different nonce, as such a token can never verify.

.. _nRF Cloud Attestation API: https://docs.nrfcloud.com/api/verify-attestation-token
