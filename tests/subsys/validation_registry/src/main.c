/* Copyright (c) 2026 Embeint Inc
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <infuse/validation/registry.h>
#include <zephyr/ztest.h>

static unsigned int prepare_calls;
static unsigned int post_calls;

#ifndef CONFIG_TEST_REGISTRY_EMPTY
static int prepare(void)
{
	prepare_calls++;
	return 0;
}
static int pass(void)
{
	post_calls++;
	return 0;
}
static int fail(void)
{
	post_calls++;
	return -EIO;
}
static int positive_failure(void)
{
	post_calls++;
	return 1;
}
INFUSE_VALIDATION_TEST_DEFINE(test_prepare, INFUSE_VALIDATION_PREPARE, prepare);
INFUSE_VALIDATION_TEST_DEFINE(test_pass, INFUSE_VALIDATION_AFTER_BUILTIN, pass);
INFUSE_VALIDATION_TEST_DEFINE(test_fail, INFUSE_VALIDATION_AFTER_BUILTIN, fail);
INFUSE_VALIDATION_TEST_DEFINE(test_positive_failure, INFUSE_VALIDATION_AFTER_BUILTIN,
			      positive_failure);
#endif

ZTEST(registry, test_phase_selection_and_accounting)
{
	struct infuse_validation_results results = {0};

	zassert_ok(infuse_validation_run_registered(INFUSE_VALIDATION_PREPARE, &results));
	zassert_equal(post_calls, 0);
	if (IS_ENABLED(CONFIG_TEST_REGISTRY_EMPTY)) {
		zassert_equal(results.registered, 0);
		zassert_equal(prepare_calls, 0);
	} else {
		zassert_equal(prepare_calls, 1);
		zassert_equal(results.registered, 1);
		zassert_equal(results.passed, 1);
		zassert_equal(results.failed, 0);
	}
	zassert_ok(infuse_validation_run_registered(INFUSE_VALIDATION_AFTER_BUILTIN, &results));
	if (IS_ENABLED(CONFIG_TEST_REGISTRY_EMPTY)) {
		zassert_equal(results.registered, 0);
		zassert_equal(results.passed, 0);
		zassert_equal(results.failed, 0);
	} else {
		zassert_equal(post_calls, 3); /* Failure does not stop later tests. */
		zassert_equal(prepare_calls, 1);
		zassert_equal(results.registered, 4);
		zassert_equal(results.passed, 2);
		zassert_equal(results.failed, 2);
	}
	/* Running the phase again accumulates into caller-owned counters. */
	zassert_ok(infuse_validation_run_registered(INFUSE_VALIDATION_AFTER_BUILTIN, &results));
	zassert_equal(results.registered, IS_ENABLED(CONFIG_TEST_REGISTRY_EMPTY) ? 0 : 7);
	zassert_equal(results.passed, IS_ENABLED(CONFIG_TEST_REGISTRY_EMPTY) ? 0 : 3);
	zassert_equal(results.failed, IS_ENABLED(CONFIG_TEST_REGISTRY_EMPTY) ? 0 : 4);
}

ZTEST(registry, test_invalid_arguments)
{
	struct infuse_validation_results results = {0};

	zassert_equal(infuse_validation_run_registered(INFUSE_VALIDATION_PREPARE, NULL), -EINVAL);
	zassert_equal(infuse_validation_run_registered(99, &results), -EINVAL);
	zassert_equal(results.registered, 0);
}
ZTEST_SUITE(registry, NULL, NULL, NULL, NULL, NULL);
