/**
 * @file
 * @copyright 2026 Embeint Holdings Pty Ltd
 * @author Jordan Yates <jordan@embeint.com>
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */

#include <errno.h>
#include <stdbool.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <soc.h>

#include <infuse/crypto/stm32_saes.h>

#ifndef SAES
#error "SAES peripheral not present on this SoC"
#endif

/* SAES initialisation (RNG fetch) and key load timeout */
#define STM32_SAES_TIMEOUT_US 10000

static K_MUTEX_DEFINE(stm32_saes_lock);
static struct k_spinlock stm32_saes_rng_lock;

static int stm32_saes_wait(volatile uint32_t *reg, uint32_t mask, uint32_t value)
{
	for (int i = 0; i < STM32_SAES_TIMEOUT_US; i++) {
		if ((*reg & mask) == value) {
			return 0;
		}
		k_busy_wait(1);
	}
	return -ETIMEDOUT;
}

static int stm32_saes_enable(bool *shsi_enabled)
{
	k_spinlock_key_t key;
	bool rng_clock, rng_enabled;
	int rc;

	/* The SAES kernel clock is not requested automatically */
	*shsi_enabled = READ_BIT(RCC->CR, RCC_CR_SHSION) != 0;
	SET_BIT(RCC->CR, RCC_CR_SHSION);
	rc = stm32_saes_wait(&RCC->CR, RCC_CR_SHSIRDY, RCC_CR_SHSIRDY);
	if (rc < 0) {
		return rc;
	}

	/* SAES fetches a random number from the RNG when leaving reset. The RNG is otherwise
	 * managed by the entropy driver, so its state is restored once the fetch completes.
	 */
	key = k_spin_lock(&stm32_saes_rng_lock);
	rng_clock = READ_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_RNGEN) != 0;
	SET_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_RNGEN);
	(void)READ_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_RNGEN);
	rng_enabled = READ_BIT(RNG->CR, RNG_CR_RNGEN) != 0;
	SET_BIT(RNG->CR, RNG_CR_RNGEN);

	SET_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_SAESEN);
	SET_BIT(RCC->AHB2RSTR1, RCC_AHB2RSTR1_SAESRST);
	CLEAR_BIT(RCC->AHB2RSTR1, RCC_AHB2RSTR1_SAESRST);
	(void)READ_BIT(RCC->AHB2RSTR1, RCC_AHB2RSTR1_SAESRST);

	rc = stm32_saes_wait(&SAES->SR, AES_SR_BUSY, 0);
	if ((rc == 0) && (READ_BIT(SAES->ISR, AES_ISR_RNGEIF) != 0)) {
		rc = -EIO;
	}

	if (!rng_enabled) {
		CLEAR_BIT(RNG->CR, RNG_CR_RNGEN);
	}
	if (!rng_clock) {
		CLEAR_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_RNGEN);
	}
	k_spin_unlock(&stm32_saes_rng_lock, key);
	return rc;
}

static void stm32_saes_disable(bool shsi_enabled)
{
	/* Clear the loaded key and data before gating the clocks */
	SET_BIT(SAES->CR, AES_CR_IPRST);
	CLEAR_BIT(SAES->CR, AES_CR_IPRST);
	CLEAR_BIT(RCC->AHB2ENR1, RCC_AHB2ENR1_SAESEN);
	if (!shsi_enabled) {
		CLEAR_BIT(RCC->CR, RCC_CR_SHSION);
	}
}

static int stm32_saes_dhuk_ecb(const uint8_t *input, uint8_t *output, size_t len)
{
	int rc;

	/* 32 bit data without swapping, encryption, ECB, 256 bit DHUK */
	WRITE_REG(SAES->CR, AES_CR_KEYSIZE | AES_CR_KEYSEL_0);
	rc = stm32_saes_wait(&SAES->SR, AES_SR_KEYVALID, AES_SR_KEYVALID);
	if (rc < 0) {
		return rc;
	}
	SET_BIT(SAES->CR, AES_CR_EN);

	for (size_t offset = 0; offset < len; offset += STM32_SAES_BLOCK_SIZE) {
		/* First word in is the most significant word of the block */
		for (int i = 0; i < STM32_SAES_BLOCK_SIZE; i += 4) {
			WRITE_REG(SAES->DINR, sys_get_be32(input + offset + i));
		}
		rc = stm32_saes_wait(&SAES->ISR, AES_ISR_CCF, AES_ISR_CCF);
		if (rc < 0) {
			break;
		}
		for (int i = 0; i < STM32_SAES_BLOCK_SIZE; i += 4) {
			sys_put_be32(READ_REG(SAES->DOUTR), output + offset + i);
		}
		WRITE_REG(SAES->ICR, AES_ICR_CCF);
	}

	CLEAR_BIT(SAES->CR, AES_CR_EN);
	return rc;
}

int stm32_saes_dhuk_encrypt(const uint8_t *input, uint8_t *output, size_t len)
{
	bool shsi_enabled;
	int rc;

	if ((len % STM32_SAES_BLOCK_SIZE) != 0) {
		return -EINVAL;
	}

	k_mutex_lock(&stm32_saes_lock, K_FOREVER);
	rc = stm32_saes_enable(&shsi_enabled);
	if (rc == 0) {
		rc = stm32_saes_dhuk_ecb(input, output, len);
	}
	stm32_saes_disable(shsi_enabled);
	k_mutex_unlock(&stm32_saes_lock);
	return rc;
}
