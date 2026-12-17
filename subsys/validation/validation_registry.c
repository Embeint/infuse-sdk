/* Copyright (c) 2026 Embeint Inc
 * SPDX-License-Identifier: FSL-1.1-ALv2
 */
#include <errno.h>
#include <infuse/validation/core.h>
#include <infuse/validation/registry.h>

int infuse_validation_run_registered(enum infuse_validation_phase phase,
				     struct infuse_validation_results *results)
{
	if (results == NULL ||
	    (phase != INFUSE_VALIDATION_PREPARE && phase != INFUSE_VALIDATION_AFTER_BUILTIN)) {
		return -EINVAL;
	}
	STRUCT_SECTION_FOREACH(infuse_validation_test, test) {
		if (test->phase != phase) {
			continue;
		}
		results->registered++;
		VALIDATION_REPORT_INFO(test->name, "Starting registered test");
		int rc = test->run();

		if (rc == 0) {
			results->passed++;
			VALIDATION_REPORT_PASS(test->name, "PASSED");
		} else {
			results->failed++;
			VALIDATION_REPORT_ERROR(test->name, "FAILED (%d)", rc);
		}
	}
	return 0;
}
