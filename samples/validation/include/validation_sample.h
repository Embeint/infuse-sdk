/**
 * @file
 * @brief Validation sample test accounting
 * @copyright 2026 Embeint Holdings Pty Ltd
 *
 * SPDX-License-Identifier: FSL-1.1-ALv2
 *
 * Interface for adding tests to the validation sample. Each test
 * contributes to the final "SYS" pass/fail summary reported by the
 * sample once all registered tests have completed.
 *
 * Tests are typically run from their own thread, so that they execute
 * in parallel with the built-in validators:
 *
 * @code{.c}
 * static int custom_validator(void *a, void *b, void *c)
 * {
 *         validation_sample_test_start();
 *         validation_sample_test_done(custom_validation_run());
 *         return 0;
 * }
 *
 * K_THREAD_DEFINE(custom_thread, 2048, custom_validator, NULL, NULL, NULL, 5, 0, 0);
 * @endcode
 */

#ifndef INFUSE_SAMPLES_VALIDATION_SAMPLE_H_
#define INFUSE_SAMPLES_VALIDATION_SAMPLE_H_

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register a test as started
 *
 * The sample waits for all started tests to complete before reporting the
 * final result. To prevent the sample completing early, this must be the first
 * action of the test thread, before any blocking operation.
 */
void validation_sample_test_start(void);

/**
 * @brief Register a test as completed
 *
 * Each call must match a previous call to @ref validation_sample_test_start.
 *
 * @param rc Test result, 0 for pass, any other value for failure
 */
void validation_sample_test_done(int rc);

#ifdef __cplusplus
}
#endif

#endif /* INFUSE_SAMPLES_VALIDATION_SAMPLE_H_ */
