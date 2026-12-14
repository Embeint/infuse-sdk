/**
 * @file
 * @brief Nordic CRACEN Isolated Key Generator (IKG)
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * Register level driver for the IKG identity key, following the sequences of the nRF Connect
 * SDK SilexPK library, whose register definitions and PKE microcode are exported to sdk-nrf.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/misc/nordic_cracen/nordic_cracen.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include <hal/nrf_cracen.h>
#include <hal/nrf_cracen_rng.h>
#include <cracen/lib_kmu.h>

#include <ba414/op_slots.h>
#include <ba414/regs_addr.h>
#include <ik/regs_addr.h>
#include <ik/regs_commands.h>

#include <infuse/crypto/cracen_ikg.h>

#if defined(CONFIG_SOC_NRF54L05) || defined(CONFIG_SOC_NRF54L10) || defined(CONFIG_SOC_NRF54L15)
/* Base CRACEN: PKE microcode must be loaded by software */
#include <microcode_binary.h>
#define CRACEN_LOAD_MICROCODE 1
#else
/* CRACEN Lite: IKG reads the TRNG directly, which needs its health tests reconfigured */
#define CRACEN_LITE 1
#endif

#define CRACEN_DEV           DEVICE_DT_GET_ONE(nordic_nrf_cracen)
#define CRACEN_MODULES       (NRF_CRACEN_MODULE_PKE_IKG_MASK | NRF_CRACEN_MODULE_RNG_MASK)
#define PK_REGS              ((mem_addr_t) & NRF_CRACENCORE->PK)
#define PK_CRYPTORAM         ((mem_addr_t)NRF_CRACENCORE + 0x8000)
#define PK_MICROCODE         ((mem_addr_t)NRF_CRACENCORE + 0xC000)
/* Not exported by SilexPK headers */
#define PK_BUSY_MASK_BA414EP 0x00010000
#define PK_BUSY_MASK_IK      0x00050000
#define IK_ENTROPY_ERROR     0xc6
#define PK_STATUS_MASK       0x1FFF0
#define PK_STATUS_INV_SIG    BIT(9)
#define PK_STATUS_NOT_INV    BIT(11)
/* secp256r1 */
#define IK_OPSZ              32
#define IK_MAX_ATTEMPTS      255
/* Slowest IKG operations take up to 80 ms on CRACEN Lite */
#define IK_TIMEOUT           K_SECONDS(1)
#define IKG_SEED_SIZE        (CRACEN_IKG_SEED_KMU_SLOTS * 16)

/* Primary seed slot metadata, bit compatible with the nRF Connect SDK CRACEN KMU driver */
#define KMU_METADATA_SCHEME_SEED    (1 << 4)
#define KMU_METADATA_SIZE_384_SEED  (5 << 20)
#define KMU_METADATA_RPOLICY_LOCKED (LIB_KMU_REV_POLICY_LOCKED << 23)
#define KMU_METADATA_SEED                                                                          \
	(KMU_METADATA_SCHEME_SEED | KMU_METADATA_SIZE_384_SEED | KMU_METADATA_RPOLICY_LOCKED)
#define KMU_METADATA_SECONDARY_SLOT UINT32_MAX

static uint32_t slot_size;

static void pk_wr(uint32_t offset, uint32_t value)
{
	sys_write32(value, PK_REGS + offset);
}

static uint32_t pk_rd(uint32_t offset)
{
	return sys_read32(PK_REGS + offset);
}

/* Big endian operands are stored at the end of their slot. Word accesses only, as required by
 * the nRF54LM20.
 */
static mem_addr_t operand(int slot)
{
	return PK_CRYPTORAM + (slot * slot_size) + slot_size - IK_OPSZ;
}

static void operand_write(int slot, const uint8_t *src)
{
	for (int i = 0; i < IK_OPSZ; i += 4) {
		sys_write32(UNALIGNED_GET((const uint32_t *)(src + i)), operand(slot) + i);
	}
}

static void operand_read(int slot, uint8_t *dst)
{
	for (int i = 0; i < IK_OPSZ; i += 4) {
		UNALIGNED_PUT(sys_read32(operand(slot) + i), (uint32_t *)(dst + i));
	}
}

static bool pk_busy(void)
{
	return (pk_rd(IK_REG_PK_STATUS) & PK_BUSY_MASK_IK) ||
	       (pk_rd(PK_REG_STATUS) & PK_BUSY_MASK_BA414EP);
}

static int pk_wait_idle(void)
{
	k_timepoint_t timeout = sys_timepoint_calc(IK_TIMEOUT);

	while (pk_busy()) {
		if (sys_timepoint_expired(timeout)) {
			return -ETIMEDOUT;
		}
	}
	return 0;
}

static void cracen_release(void)
{
	/* Powering down the modules also recovers an engine that never went idle */
	nrf_cracen_module_disable(NRF_CRACEN, CRACEN_MODULES);
	nrf_cracen_event_clear(NRF_CRACEN, NRF_CRACEN_EVENT_PKE_IKG);
	nordic_cracen_release(CRACEN_DEV);
}

static int cracen_acquire(void)
{
	int rc;

	(void)nordic_cracen_acquire(CRACEN_DEV, K_FOREVER);
	nrf_cracen_module_enable(NRF_CRACEN, CRACEN_MODULES);
#ifdef CRACEN_LITE
	nrf_cracen_rng_repeatthreshold_set(NRF_CRACENCORE, 21);
	nrf_cracen_rng_proptestcutoff_set(NRF_CRACENCORE, 311);
#endif
	/* Engines report busy while initialising after power on */
	rc = pk_wait_idle();
	if (rc != 0) {
		cracen_release();
	}
	return rc;
}

static int ik_run(void)
{
	k_timepoint_t timeout = sys_timepoint_calc(IK_TIMEOUT);
	uint32_t status;

	barrier_dmem_fence_full();
	pk_wr(IK_REG_PK_CONTROL, IK_PK_CONTROL_START_OP | IK_PK_CONTROL_CLEAR_IRQ);
	while (pk_busy()) {
		if (IS_ENABLED(CRACEN_LITE) && (pk_rd(IK_REG_STATUS) == IK_ENTROPY_ERROR)) {
			/* Transient, the whole operation must be retried. Abort the operation and
			 * wait for the engine to go idle before issuing any other command.
			 */
			pk_wr(IK_REG_SOFT_RST, 1);
			pk_wr(IK_REG_SOFT_RST, 0);
			return pk_wait_idle() == 0 ? -EAGAIN : -ETIMEDOUT;
		}
		if (sys_timepoint_expired(timeout)) {
			return -ETIMEDOUT;
		}
	}
	if (pk_rd(IK_REG_PK_STATUS) & 0x3) {
		return -EIO;
	}
	status = pk_rd(PK_REG_STATUS) & PK_STATUS_MASK;
	if (status == 0) {
		return 0;
	}
	/* Can be caused by side channel countermeasures */
	return (status & (PK_STATUS_INV_SIG | PK_STATUS_NOT_INV)) ? -EAGAIN : -EIO;
}

static int ik_enter(void)
{
	k_timepoint_t timeout;
	uint32_t status;

	/* Seed registers can only be written by the KMU, and remain locked until reset */
	if (!nrf_cracen_seedram_lock_check(NRF_CRACEN)) {
		for (int i = 0; i < CRACEN_IKG_SEED_KMU_SLOTS; i++) {
			if (lib_kmu_push_slot(CRACEN_IKG_SEED_KMU_SLOT + i) != LIB_KMU_SUCCESS) {
				return -ENOENT;
			}
		}
		nrf_cracen_seedram_lock_enable_set(NRF_CRACEN, true);
	}

	/* Derive the keys from the seed */
	pk_wr(IK_REG_SOFT_RST, 1);
	pk_wr(IK_REG_SOFT_RST, 0);
	timeout = sys_timepoint_calc(IK_TIMEOUT);
	while ((status = pk_rd(IK_REG_STATUS)) & IK_CTRDRBG_BUSY) {
		if (sys_timepoint_expired(timeout)) {
			return -ETIMEDOUT;
		}
	}
	if (status & IK_CATASTROPHIC_ERR) {
		return -EIO;
	}
	pk_wr(IK_REG_INITDATA, 1);
	pk_wr(IK_REG_START, 1);
	timeout = sys_timepoint_calc(IK_TIMEOUT);
	while (true) {
		status = pk_rd(IK_REG_STATUS);
		if ((status & 0x3) || (status & IK_CATASTROPHIC_ERR)) {
			return -EIO;
		}
		if (status & IK_KEYGEN_OK) {
			break;
		}
		if (sys_timepoint_expired(timeout)) {
			return -ETIMEDOUT;
		}
	}

	pk_wr(PK_REG_CONTROL, PK_RB_CONTROL_CLEAR_IRQ);
	/* Only secp256r1 identity keys are supported */
	return (pk_rd(IK_REG_HW_CONFIG) & IK_CURVE_MASK) == 0 ? 0 : -ENOTSUP;
}

static int ik_operation(uint32_t command, const uint8_t *in, int in_slot, uint8_t *out,
			int out_slot)
{
	static bool initialised;
	int exit_rc;
	int rc;

	rc = cracen_acquire();
	if (rc != 0) {
		return rc;
	}
	if (!initialised) {
#ifdef CRACEN_LOAD_MICROCODE
		for (size_t i = 0; i < ARRAY_SIZE(ba414ep_ucode); i++) {
			sys_write32(ba414ep_ucode[i], PK_MICROCODE + (4 * i));
		}
#endif
		slot_size = (pk_rd(PK_REG_HWCONFIG) & 0xFFF) > 0x200 ? 0x400 : 0x200;
		initialised = true;
	}

	rc = -EAGAIN;
	for (int i = 0; (rc == -EAGAIN) && (i < IK_MAX_ATTEMPTS); i++) {
		rc = ik_enter();
		if (rc != 0) {
			break;
		}
		pk_wr(IK_REG_PK_COMMAND, command & 0x301);
		if (in != NULL) {
			operand_write(in_slot, in);
		}
		rc = ik_run();
		if (rc == 0) {
			/* Outputs occupy two consecutive slots */
			operand_read(out_slot, out);
			operand_read(out_slot + 1, out + IK_OPSZ);
		} else if (rc == -ETIMEDOUT) {
			/* No further commands to an engine that is still busy */
			break;
		}
		pk_wr(IK_REG_PK_COMMAND, PK_OP_IK_EXIT & 0x301);
		exit_rc = ik_run();
		if ((exit_rc == -ETIMEDOUT) || ((rc == 0) && (exit_rc != 0))) {
			rc = exit_rc;
		}
	}
	cracen_release();
	return rc;
}

static int seed_slots_empty(void)
{
	int empty = 0;

	for (int i = 0; i < CRACEN_IKG_SEED_KMU_SLOTS; i++) {
		empty += lib_kmu_is_slot_empty(CRACEN_IKG_SEED_KMU_SLOT + i) ? 1 : 0;
	}
	return empty;
}

int cracen_ikg_seed_init(void)
{
	uint8_t seed[IKG_SEED_SIZE];
	struct kmu_src src = {.rpolicy = LIB_KMU_REV_POLICY_LOCKED};
	int empty = seed_slots_empty();
	int rc;

	if (empty == 0) {
		return 0;
	}
	if (empty != CRACEN_IKG_SEED_KMU_SLOTS) {
		/* LOCKED slots cannot be revoked, recovery requires an ERASEALL */
		return -EIO;
	}

	rc = sys_csrand_get(seed, sizeof(seed));
	if (rc != 0) {
		return rc;
	}
	for (int i = 0; i < CRACEN_IKG_SEED_KMU_SLOTS; i++) {
		memcpy(src.value, seed + (16 * i), sizeof(src.value));
		src.dest = (uintptr_t)&NRF_CRACEN->SEED[4 * i];
		src.metadata = i == 0 ? KMU_METADATA_SEED : KMU_METADATA_SECONDARY_SLOT;
		if (lib_kmu_provision_slot(CRACEN_IKG_SEED_KMU_SLOT + i, &src) != LIB_KMU_SUCCESS) {
			rc = -EIO;
			break;
		}
	}
	memset(seed, 0x00, sizeof(seed));
	memset(&src, 0x00, sizeof(src));
	return rc == 0 ? 1 : rc;
}

int cracen_ikg_identity_public_key(uint8_t public_key[CRACEN_IKG_PUBLIC_KEY_SIZE])
{
	if (seed_slots_empty() != 0) {
		return -ENOENT;
	}
	public_key[0] = 0x04;
	return ik_operation(PK_OP_IK_PUB_GEN, NULL, 0, public_key + 1, OP_SLOT_IK_PUBKEY_Q);
}

int cracen_ikg_identity_sign_hash(const uint8_t hash[CRACEN_IKG_HASH_SIZE],
				  uint8_t signature[CRACEN_IKG_SIGNATURE_SIZE])
{
	if (seed_slots_empty() != 0) {
		return -ENOENT;
	}
	return ik_operation(PK_OP_IK_ECDSA_SIGN, hash, OP_SLOT_ECDSA_SGN_H, signature,
			    OP_SLOT_ECDSA_SGN_R);
}
