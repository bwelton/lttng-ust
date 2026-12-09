/*
 * SPDX-License-Identifier: LGPL-2.1-only
 */

#define _LGPL_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <urcu/tls-compat.h>

#include <lttng/ust-error.h>

#include "lttng-tracer-core.h"
#include "lttng-ust-app-command.h"

struct lttng_ust_app_command_registration {
	uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN];
	uint32_t command_id;
	lttng_ust_app_command_callback callback;
	void *userdata;
	struct lttng_ust_app_command_registration *next;
};

static struct lttng_ust_app_command_registration *registrations;
/* Acquire registry_mutex before ust_fork_mutex and ust_mutex. */
static pthread_mutex_t registry_mutex = PTHREAD_MUTEX_INITIALIZER;
static DEFINE_URCU_TLS(unsigned int, registry_nesting);

static int registry_lock(void)
{
	int ret;

	if (URCU_TLS(registry_nesting)++)
		return 0;
#ifdef LTTNG_UST_APP_COMMAND_TEST
	ret = lttng_ust_app_command_test_mutex_lock(&registry_mutex);
#else
	ret = pthread_mutex_lock(&registry_mutex);
#endif
	if (ret) {
		URCU_TLS(registry_nesting)--;
		return -ret;
	}
	return 0;
}

static int registry_unlock(void)
{
	int ret;

	if (!URCU_TLS(registry_nesting))
		return -EPERM;
	if (URCU_TLS(registry_nesting) > 1) {
		URCU_TLS(registry_nesting)--;
		return 0;
	}
	ret = pthread_mutex_unlock(&registry_mutex);
	if (ret)
		return -ret;
	URCU_TLS(registry_nesting) = 0;
	return 0;
}

static int registration_matches(
		const struct lttng_ust_app_command_registration *registration,
		const uint8_t *provider_id, uint32_t command_id)
{
	return registration->command_id == command_id &&
		!memcmp(registration->provider_id, provider_id,
			LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN);
}

int lttng_ust_app_command_register(
		const uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN],
		uint32_t command_id, lttng_ust_app_command_callback callback,
		void *userdata)
{
	struct lttng_ust_app_command_registration *registration, *new_registration;
	int ret, unlock_ret;

	if (!provider_id || !callback)
		return -EINVAL;

	new_registration = calloc(1, sizeof(*new_registration));
	if (!new_registration)
		return -ENOMEM;
	memcpy(new_registration->provider_id, provider_id,
		LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN);
	new_registration->command_id = command_id;
	new_registration->callback = callback;
	new_registration->userdata = userdata;

	ret = registry_lock();
	if (ret)
		goto end;
	for (registration = registrations; registration;
			registration = registration->next) {
		if (registration_matches(registration, provider_id, command_id)) {
			ret = -EEXIST;
			goto unlock;
		}
	}
	new_registration->next = registrations;
	registrations = new_registration;
	new_registration = NULL;

unlock:
	unlock_ret = registry_unlock();
	if (!ret)
		ret = unlock_ret;
end:
	free(new_registration);
	return ret;
}

int lttng_ust_app_command_unregister(
		const uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN],
		uint32_t command_id)
{
	struct lttng_ust_app_command_registration **cursor;
	struct lttng_ust_app_command_registration *removed = NULL;
	int ret, unlock_ret;

	if (!provider_id)
		return -EINVAL;

	ret = registry_lock();
	if (ret)
		return ret;
	for (cursor = &registrations; *cursor; cursor = &(*cursor)->next) {
		if (registration_matches(*cursor, provider_id, command_id)) {
			removed = *cursor;
			*cursor = removed->next;
			break;
		}
	}
	ret = removed ? 0 : -ENOENT;
	unlock_ret = registry_unlock();
	if (!ret)
		ret = unlock_ret;
	free(removed);
	return ret;
}

int lttng_ust_app_command_dispatch(
		const struct lttng_ust_abi_app_command *request,
		struct lttng_ust_abi_app_command_reply *reply)
{
	struct lttng_ust_app_command_registration *registration;
	lttng_ust_app_command_callback callback;
	void *userdata;
	uint32_t reply_len = 0;
	int32_t application_status;
	int ret, unlock_ret;

	if (!reply)
		return -EINVAL;
	memset(reply, 0, sizeof(*reply));
	reply->version = LTTNG_UST_APP_COMMAND_VERSION;
	if (!request || request->version != LTTNG_UST_APP_COMMAND_VERSION ||
			request->data_len > LTTNG_UST_APP_COMMAND_DATA_MAX_LEN)
		return -EINVAL;

	ret = registry_lock();
	if (ret)
		return ret;
	if (!registrations) {
		ret = -ENOSYS;
		goto unlock;
	}
	for (registration = registrations; registration;
			registration = registration->next) {
		if (registration_matches(registration, request->provider_id,
				request->command_id))
			break;
	}
	if (!registration) {
		ret = -ENOENT;
		goto unlock;
	}

	callback = registration->callback;
	userdata = registration->userdata;
	application_status = callback(request->version, request->data,
		request->data_len, reply->data, sizeof(reply->data), &reply_len,
		userdata);
	/* The registration may have removed and freed itself in the callback. */
	reply->application_status = application_status;
	if (reply_len > sizeof(reply->data)) {
		ret = -EINVAL;
		goto unlock;
	}
	reply->data_len = reply_len;
	memset(reply->data + reply_len, 0, sizeof(reply->data) - reply_len);
	ret = 0;

unlock:
	unlock_ret = registry_unlock();
	if (!ret)
		ret = unlock_ret;
	if (ret) {
		reply->data_len = 0;
		memset(reply->data, 0, sizeof(reply->data));
	}
	return ret;
}

int lttng_ust_app_command_handle(uint32_t handle,
		const struct lttng_ust_abi_app_command *request,
		struct lttng_ust_abi_app_command_reply *reply)
{
	int ret;

	if (handle != LTTNG_UST_ABI_ROOT_HANDLE)
		return -EINVAL;

	ust_unlock();
	ret = lttng_ust_app_command_dispatch(request, reply);
	if (ust_lock()) {
		if (reply) {
			reply->data_len = 0;
			memset(reply->data, 0, sizeof(reply->data));
		}
		return -LTTNG_UST_ERR_EXITING;
	}
	return ret;
}

int lttng_ust_app_command_lock(void)
{
	return registry_lock();
}

int lttng_ust_app_command_unlock(void)
{
	return registry_unlock();
}

void lttng_ust_app_command_alloc_tls(void)
{
	__asm__ __volatile__ ("" : : "m" (URCU_TLS(registry_nesting)));
}
