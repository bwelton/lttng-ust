/*
 * SPDX-License-Identifier: LGPL-2.1-only
 *
 * Application command callback registry.
 */

#ifndef _LTTNG_UST_APP_COMMAND_H
#define _LTTNG_UST_APP_COMMAND_H

#include <stdint.h>

#include <lttng/ust-abi.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LTTNG_UST_APP_COMMAND_VERSION \
	LTTNG_UST_ABI_APP_COMMAND_VERSION
#define LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN \
	LTTNG_UST_ABI_APP_COMMAND_PROVIDER_ID_LEN
#define LTTNG_UST_APP_COMMAND_DATA_MAX_LEN \
	LTTNG_UST_ABI_APP_COMMAND_DATA_MAX_LEN

typedef int32_t (*lttng_ust_app_command_callback)(uint32_t version,
		const uint8_t *data, uint32_t data_len,
		uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata);

/* Callbacks run without the listener lock and must be short and bounded.
 * The return value is the application status.
 */
int lttng_ust_app_command_register(
		const uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN],
		uint32_t command_id, lttng_ust_app_command_callback callback,
		void *userdata);

/* External unregistration waits for active callbacks.
 * A callback may unregister or replace itself.
 */
int lttng_ust_app_command_unregister(
		const uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN],
		uint32_t command_id);

#ifdef __cplusplus
}
#endif

#endif /* _LTTNG_UST_APP_COMMAND_H */
