/* Copyright (c) 2026 Embeint Inc
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */
#ifndef INFUSE_VALIDATION_REGISTRY_H_
#define INFUSE_VALIDATION_REGISTRY_H_

#include <stddef.h>
#include <zephyr/sys/iterable_sections.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Preparation runs after device init, before built-in validation threads start.
 * Additional tests run serially after all built-in validators finish.
 * Both phases run in thread context and may block. Callbacks must return
 * zero for pass, nonzero for failure; report measurements with core.h macros.
 * Callbacks must leave shared resources in a state suitable for later tests.
 */
enum infuse_validation_phase {
	INFUSE_VALIDATION_PREPARE,
	INFUSE_VALIDATION_AFTER_BUILTIN,
};

struct infuse_validation_test {
	const char *name;
	int (*run)(void);
	enum infuse_validation_phase phase;
};

struct infuse_validation_results {
	size_t registered;
	size_t passed;
	size_t failed;
};

/** Register a named test from any linked application or Zephyr module.
 * Ordering within a phase is unspecified: tests must not depend on that order.
 */
#define INFUSE_VALIDATION_TEST_DEFINE(_name, _phase, _run)                                         \
	static const STRUCT_SECTION_ITERABLE(infuse_validation_test, _name) = {                    \
		.name = #_name,                                                                    \
		.run = _run,                                                                       \
		.phase = _phase,                                                                   \
	}

/** Run one phase, adding results to the caller's initialized counters.
 * Test failures are counted and reported without preventing subsequent tests.
 * Returns zero when the phase ran, -EINVAL for invalid arguments.
 */
int infuse_validation_run_registered(enum infuse_validation_phase phase,
				     struct infuse_validation_results *results);

#ifdef __cplusplus
}
#endif
#endif
