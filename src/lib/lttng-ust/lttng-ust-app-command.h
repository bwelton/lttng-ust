/*
 * SPDX-License-Identifier: LGPL-2.1-only
 */

#ifndef _LTTNG_UST_APP_COMMAND_INTERNAL_H
#define _LTTNG_UST_APP_COMMAND_INTERNAL_H

#include <lttng/ust-app-command.h>

#ifdef LTTNG_UST_APP_COMMAND_TEST
#include <pthread.h>
#endif

int lttng_ust_app_command_dispatch(
		const struct lttng_ust_abi_app_command *request,
		struct lttng_ust_abi_app_command_reply *reply)
	__attribute__((visibility("hidden")));

/* Called with one ust_mutex nesting level held, which is retained on return. */
int lttng_ust_app_command_handle(uint32_t handle,
		const struct lttng_ust_abi_app_command *request,
		struct lttng_ust_abi_app_command_reply *reply)
	__attribute__((visibility("hidden")));

int lttng_ust_app_command_lock(void)
	__attribute__((visibility("hidden")));
int lttng_ust_app_command_unlock(void)
	__attribute__((visibility("hidden")));
void lttng_ust_app_command_alloc_tls(void)
	__attribute__((visibility("hidden")));

#ifdef LTTNG_UST_APP_COMMAND_TEST
int lttng_ust_app_command_test_mutex_lock(pthread_mutex_t *mutex);
#endif

#endif /* _LTTNG_UST_APP_COMMAND_INTERNAL_H */
