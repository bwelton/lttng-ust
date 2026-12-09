/*
 * SPDX-License-Identifier: LGPL-2.1-only
 */

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <lttng/ust-app-command.h>
#include <lttng/ust-ctl.h>
#include <lttng/ust-error.h>

#include "common/ustcomm.h"
#include "lib/lttng-ust/lttng-tracer-core.h"
#include "lib/lttng-ust/lttng-ust-app-command.h"
#include "tap.h"

DEFINE_LTTNG_UST_SIGBUS_STATE();

#define COMMAND_ECHO		0x1000
#define COMMAND_STATUS		0x1001
#define COMMAND_LOCK		0x1002
#define COMMAND_SELF_REMOVE	0x1003
#define COMMAND_REPLACE		0x1004
#define COMMAND_WAIT		0x1005
#define COMMAND_CONCURRENT	0x1006

static const uint8_t provider_a[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN] = {
	0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
	0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
};
static const uint8_t provider_b[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN] = {
	0xf0, 0xe1, 0xd2, 0xc3, 0xb4, 0xa5, 0x96, 0x87,
	0x78, 0x69, 0x5a, 0x4b, 0x3c, 0x2d, 0x1e, 0x00,
};

static int ust_lock_depth;
static int next_ust_lock_result;

int ust_lock(void)
{
	int ret = next_ust_lock_result;

	ust_lock_depth++;
	next_ust_lock_result = 0;
	return ret;
}

void ust_unlock(void)
{
	assert(ust_lock_depth > 0);
	ust_lock_depth--;
}

static void init_request(struct lttng_ust_abi_app_command *request,
		const uint8_t *provider_id, uint32_t command_id,
		const uint8_t *data, uint32_t data_len)
{
	memset(request, 0, sizeof(*request));
	request->version = LTTNG_UST_APP_COMMAND_VERSION;
	request->command_id = command_id;
	request->data_len = data_len;
	memcpy(request->provider_id, provider_id,
		LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN);
	assert(data_len <= LTTNG_UST_APP_COMMAND_DATA_MAX_LEN);
	if (data_len)
		memcpy(request->data, data, data_len);
}

static int bytes_are_zero(const uint8_t *data, uint32_t data_len)
{
	uint32_t i;

	for (i = 0; i < data_len; i++) {
		if (data[i])
			return 0;
	}
	return 1;
}

struct echo_state {
	int calls;
	int data_matches;
	uint32_t version;
	uint32_t data_len;
	uint32_t reply_capacity;
	int lock_depth;
	const uint8_t *expected_data;
	uint32_t expected_len;
	int32_t application_status;
	int dirty_reply_tail;
};

static int32_t echo_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct echo_state *state = userdata;

	state->calls++;
	state->version = version;
	state->data_len = data_len;
	state->reply_capacity = reply_capacity;
	state->lock_depth = ust_lock_depth;
	state->data_matches = data_len == state->expected_len &&
		(!data_len || !memcmp(data, state->expected_data, data_len));
	assert(data_len <= reply_capacity);
	if (state->dirty_reply_tail)
		memset(reply_data, 0xcc, reply_capacity);
	memcpy(reply_data, data, data_len);
	*reply_len = data_len;
	return state->application_status;
}

static int32_t oversized_reply_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	(void) version;
	(void) data;
	(void) data_len;
	(void) userdata;
	memset(reply_data, 0xa5, reply_capacity);
	*reply_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	return 12;
}

static void test_envelopes_and_empty_registry(void)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	int ret;

	ok(sizeof(request) == 156, "Application command request is 156 bytes");
	ok(sizeof(reply) == 140, "Application command reply is 140 bytes");
	ok(sizeof(request) <= sizeof(((struct ustcomm_ust_msg *) 0)->u),
		"Request fits in the existing message union");
	ok(sizeof(reply) <= sizeof(((struct ustcomm_ust_reply *) 0)->u),
		"Reply fits in the existing reply union");
	ok(LTTNG_UST_ABI_MAJOR_VERSION == 9 &&
		LTTNG_UST_ABI_MAJOR_VERSION_OLDEST_COMPATIBLE == 8 &&
		LTTNG_UST_ABI_MINOR_VERSION == 1,
		"ABI major versions are unchanged and minor version is one");

	init_request(&request, provider_a, COMMAND_ECHO, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -ENOSYS, "Empty registry returns -ENOSYS");
	ok(reply.version == LTTNG_UST_APP_COMMAND_VERSION && reply.data_len == 0 &&
		bytes_are_zero(reply.data, sizeof(reply.data)),
		"Empty registry error has a versioned zero-data reply");

	request.version++;
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -EINVAL, "Invalid request version returns -EINVAL");
	request.version--;
	request.data_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -EINVAL, "Oversized request length returns -EINVAL");

	ok(lttng_ust_app_command_register(NULL, COMMAND_ECHO, echo_callback,
		NULL) == -EINVAL, "NULL provider ID is rejected");
	ok(lttng_ust_app_command_register(provider_a, COMMAND_ECHO, NULL,
		NULL) == -EINVAL, "NULL callback is rejected");
	ok(lttng_ust_app_command_unregister(NULL, COMMAND_ECHO) == -EINVAL,
		"NULL provider ID is rejected by unregistration");
}

static void test_registry_and_payloads(void)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	struct echo_state state;
	uint8_t binary_data[] = { 0x00, 0xff, 0x5a, 0x00, 0x81 };
	uint8_t max_data[LTTNG_UST_APP_COMMAND_DATA_MAX_LEN];
	uint8_t wrong_provider[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN];
	uint32_t i;
	int ret;

	memset(&state, 0, sizeof(state));
	for (i = 0; i < sizeof(max_data); i++)
		max_data[i] = (uint8_t) (i ^ 0xa5);
	memcpy(wrong_provider, provider_a, sizeof(wrong_provider));
	wrong_provider[7] ^= 0xff;

	ret = lttng_ust_app_command_register(provider_a, COMMAND_ECHO,
		echo_callback, &state);
	ok(ret == 0, "Callback registration succeeds");
	ret = lttng_ust_app_command_register(provider_a, COMMAND_ECHO,
		echo_callback, &state);
	ok(ret == -EEXIST, "Duplicate registration returns -EEXIST");

	init_request(&request, provider_a, COMMAND_ECHO, NULL, 0);
	request.version++;
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -EINVAL && state.calls == 0,
		"Invalid version is rejected before a registered callback");
	request.version--;
	request.data_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -EINVAL && state.calls == 0,
		"Oversized request is rejected before a registered callback");

	init_request(&request, provider_a, COMMAND_STATUS, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -ENOENT, "Unknown command ID in a nonempty registry returns -ENOENT");
	init_request(&request, wrong_provider, COMMAND_ECHO, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -ENOENT, "Unknown provider ID in a nonempty registry returns -ENOENT");

	state.expected_data = NULL;
	state.expected_len = 0;
	state.dirty_reply_tail = 1;
	init_request(&request, provider_a, COMMAND_ECHO, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && state.calls == 1, "Zero-length dispatch succeeds");
	ok(state.version == LTTNG_UST_APP_COMMAND_VERSION && state.data_len == 0 &&
		state.reply_capacity == LTTNG_UST_APP_COMMAND_DATA_MAX_LEN &&
		state.data_matches, "Zero-length callback receives the expected inputs");
	ok(reply.application_status == 0 && reply.data_len == 0,
		"Zero-length reply succeeds");
	ok(bytes_are_zero(reply.data, sizeof(reply.data)),
		"Zero-length reply has a deterministic zero tail");

	state.expected_data = binary_data;
	state.expected_len = sizeof(binary_data);
	init_request(&request, provider_a, COMMAND_ECHO, binary_data,
		sizeof(binary_data));
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && state.data_matches, "Binary request data reaches the callback");
	ok(reply.data_len == sizeof(binary_data) &&
		!memcmp(reply.data, binary_data, sizeof(binary_data)) &&
		bytes_are_zero(reply.data + sizeof(binary_data),
			sizeof(reply.data) - sizeof(binary_data)),
		"Binary reply data is preserved and its tail is zero");

	state.expected_data = max_data;
	state.expected_len = sizeof(max_data);
	init_request(&request, provider_a, COMMAND_ECHO, max_data, sizeof(max_data));
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && state.data_matches, "Maximum-size request reaches the callback");
	ok(reply.data_len == sizeof(max_data) &&
		!memcmp(reply.data, max_data, sizeof(max_data)),
		"Maximum-size reply is preserved");

	state.application_status = -77;
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0, "Nonzero application status does not fail transport");
	ok(reply.application_status == -77 && reply.data_len == sizeof(max_data),
		"Application status and reply data are independent");
	state.application_status = 0;

	ret = lttng_ust_app_command_register(provider_a, COMMAND_STATUS,
		oversized_reply_callback, NULL);
	assert(ret == 0);
	init_request(&request, provider_a, COMMAND_STATUS, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -EINVAL, "Oversized callback reply length returns -EINVAL");
	ok(reply.application_status == 12 && reply.data_len == 0 &&
		bytes_are_zero(reply.data, sizeof(reply.data)),
		"Oversized callback reply has zero length and zero data");

	ok(lttng_ust_app_command_unregister(provider_a, COMMAND_STATUS) == 0,
		"Oversized-reply callback unregisters");
	ok(lttng_ust_app_command_unregister(provider_a, COMMAND_ECHO) == 0,
		"Echo callback unregisters");
	init_request(&request, provider_a, COMMAND_ECHO, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -ENOSYS, "Registry is empty after unregistration");
}

static void test_listener_lock_window(void)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	struct echo_state state;
	uint8_t data = 0x5a;
	int ret;

	memset(&state, 0, sizeof(state));
	ret = lttng_ust_app_command_register(provider_a, COMMAND_LOCK,
		echo_callback, &state);
	assert(ret == 0);
	init_request(&request, provider_a, COMMAND_LOCK, NULL, 0);

	assert(ust_lock() == 0);
	ret = lttng_ust_app_command_handle(LTTNG_UST_ABI_ROOT_HANDLE + 1,
		&request, &reply);
	ok(ret == -EINVAL && ust_lock_depth == 1,
		"Non-root application command is rejected without unlocking");

	ret = lttng_ust_app_command_handle(LTTNG_UST_ABI_ROOT_HANDLE,
		&request, &reply);
	ok(ret == 0 && state.calls == 1, "Listener helper dispatches successfully");
	ok(state.lock_depth == 0, "Callback executes with global lock depth zero");
	ok(ust_lock_depth == 1, "Listener helper reacquires the global lock");
	ust_unlock();
	ok(ust_lock_depth == 0, "Test releases the global lock");

	state.expected_data = &data;
	state.expected_len = sizeof(data);
	state.dirty_reply_tail = 1;
	init_request(&request, provider_a, COMMAND_LOCK, &data, sizeof(data));
	assert(ust_lock() == 0);
	next_ust_lock_result = -1;
	ret = lttng_ust_app_command_handle(LTTNG_UST_ABI_ROOT_HANDLE,
		&request, &reply);
	ok(ret == -LTTNG_UST_ERR_EXITING && state.calls == 2 &&
		reply.data_len == 0 && bytes_are_zero(reply.data, sizeof(reply.data)),
		"Reacquisition failure reports an error with zero reply data");
	ok(ust_lock_depth == 1,
		"Global lock is still held after reacquisition failure");
	ust_unlock();

	ok(lttng_ust_app_command_unregister(provider_a, COMMAND_LOCK) == 0,
		"Lock-window callback unregisters");
}

struct self_modify_state {
	int unregister_ret;
	int register_ret;
	int calls;
};

static int32_t replacement_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct self_modify_state *state = userdata;

	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	state->calls++;
	*reply_len = 0;
	return 23;
}

static int32_t replace_self_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct self_modify_state *state = userdata;

	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	state->calls++;
	state->unregister_ret = lttng_ust_app_command_unregister(provider_b,
		COMMAND_REPLACE);
	state->register_ret = lttng_ust_app_command_register(provider_b,
		COMMAND_REPLACE, replacement_callback, state);
	*reply_len = 0;
	return 19;
}

static int32_t remove_self_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct self_modify_state *state = userdata;

	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	state->calls++;
	state->unregister_ret = lttng_ust_app_command_unregister(provider_b,
		COMMAND_SELF_REMOVE);
	*reply_len = 0;
	return 17;
}

static void test_self_modification(void)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	struct self_modify_state state;
	int ret;

	memset(&state, 0, sizeof(state));
	ret = lttng_ust_app_command_register(provider_b, COMMAND_REPLACE,
		replace_self_callback, &state);
	assert(ret == 0);
	init_request(&request, provider_b, COMMAND_REPLACE, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && reply.application_status == 19,
		"Self-replacing callback completes its original dispatch");
	ok(state.unregister_ret == 0 && state.register_ret == 0,
		"Callback can unregister and replace its own registration");
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && reply.application_status == 23 && state.calls == 2,
		"Replacement callback handles the next dispatch");
	ok(lttng_ust_app_command_unregister(provider_b, COMMAND_REPLACE) == 0,
		"Replacement callback unregisters");

	memset(&state, 0, sizeof(state));
	ret = lttng_ust_app_command_register(provider_b, COMMAND_SELF_REMOVE,
		remove_self_callback, &state);
	assert(ret == 0);
	init_request(&request, provider_b, COMMAND_SELF_REMOVE, NULL, 0);
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == 0 && reply.application_status == 17 && state.unregister_ret == 0,
		"Self-unregistering callback completes safely");
	ret = lttng_ust_app_command_dispatch(&request, &reply);
	ok(ret == -ENOSYS, "Self-unregistration removes the final registration");
}

struct wait_state {
	sem_t callback_entered;
	sem_t callback_release;
	sem_t lock_attempted;
	sem_t unregister_done;
	int trylock_ret;
	int dispatch_ret;
	int unregister_ret;
};

static int32_t waiting_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct wait_state *state = userdata;
	int ret;

	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	*reply_len = 0;
	ret = sem_post(&state->callback_entered);
	assert(ret == 0);
	ret = sem_wait(&state->callback_release);
	assert(ret == 0);
	return 0;
}

static void *waiting_dispatch_thread(void *userdata)
{
	struct wait_state *state = userdata;
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;

	init_request(&request, provider_b, COMMAND_WAIT, NULL, 0);
	state->dispatch_ret = lttng_ust_app_command_dispatch(&request, &reply);
	return NULL;
}

static __thread struct wait_state *mutex_probe_state;

int lttng_ust_app_command_test_mutex_lock(pthread_mutex_t *mutex)
{
	struct wait_state *state = mutex_probe_state;
	int ret;

	if (state) {
		state->trylock_ret = pthread_mutex_trylock(mutex);
		if (!state->trylock_ret) {
			ret = pthread_mutex_unlock(mutex);
			assert(ret == 0);
		}
		ret = sem_post(&state->lock_attempted);
		assert(ret == 0);
	}
	return pthread_mutex_lock(mutex);
}

static void *waiting_unregister_thread(void *userdata)
{
	struct wait_state *state = userdata;
	int ret;

	mutex_probe_state = state;
	state->unregister_ret = lttng_ust_app_command_unregister(provider_b,
		COMMAND_WAIT);
	ret = sem_post(&state->unregister_done);
	assert(ret == 0);
	return NULL;
}

static void test_external_unregister_waits(void)
{
	struct wait_state state;
	pthread_t dispatch_thread, unregister_thread;
	int ret, done_ret, done_errno;

	memset(&state, 0, sizeof(state));
	assert(sem_init(&state.callback_entered, 0, 0) == 0);
	assert(sem_init(&state.callback_release, 0, 0) == 0);
	assert(sem_init(&state.lock_attempted, 0, 0) == 0);
	assert(sem_init(&state.unregister_done, 0, 0) == 0);
	ret = lttng_ust_app_command_register(provider_b, COMMAND_WAIT,
		waiting_callback, &state);
	assert(ret == 0);
	assert(pthread_create(&dispatch_thread, NULL, waiting_dispatch_thread,
		&state) == 0);
	assert(sem_wait(&state.callback_entered) == 0);
	assert(pthread_create(&unregister_thread, NULL, waiting_unregister_thread,
		&state) == 0);
	assert(sem_wait(&state.lock_attempted) == 0);
	ok(state.trylock_ret == EBUSY,
		"External unregistration contends for the registry mutex");
	done_ret = sem_trywait(&state.unregister_done);
	done_errno = errno;
	ok(done_ret == -1 && done_errno == EAGAIN,
		"External unregistration remains blocked during the active callback");
	assert(sem_post(&state.callback_release) == 0);
	assert(pthread_join(dispatch_thread, NULL) == 0);
	assert(pthread_join(unregister_thread, NULL) == 0);
	ok(state.dispatch_ret == 0 && state.unregister_ret == 0,
		"Waiting dispatch and unregistration both complete successfully");
	assert(sem_destroy(&state.callback_entered) == 0);
	assert(sem_destroy(&state.callback_release) == 0);
	assert(sem_destroy(&state.lock_attempted) == 0);
	assert(sem_destroy(&state.unregister_done) == 0);
}

#define CONCURRENT_THREADS 8
#define CONCURRENT_ITERATIONS 200

struct concurrent_state {
	int active;
	int max_active;
	int calls;
	int errors;
};

static int32_t concurrent_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct concurrent_state *state = userdata;

	(void) version;
	(void) reply_capacity;
	state->active++;
	if (state->active > state->max_active)
		state->max_active = state->active;
	if (data_len != 1)
		__sync_add_and_fetch(&state->errors, 1);
	reply_data[0] = data[0];
	*reply_len = 1;
	state->calls++;
	state->active--;
	return 0;
}

static void *concurrent_dispatch_thread(void *userdata)
{
	struct concurrent_state *state = userdata;
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	uint8_t data = 0x5a;
	int i, ret;

	init_request(&request, provider_b, COMMAND_CONCURRENT, &data, 1);
	for (i = 0; i < CONCURRENT_ITERATIONS; i++) {
		ret = lttng_ust_app_command_dispatch(&request, &reply);
		if (ret || reply.application_status || reply.data_len != 1 ||
				reply.data[0] != data)
			__sync_add_and_fetch(&state->errors, 1);
	}
	return NULL;
}

static void test_concurrent_dispatch(void)
{
	struct concurrent_state state;
	pthread_t threads[CONCURRENT_THREADS];
	int i, ret;

	memset(&state, 0, sizeof(state));
	ret = lttng_ust_app_command_register(provider_b, COMMAND_CONCURRENT,
		concurrent_callback, &state);
	assert(ret == 0);
	for (i = 0; i < CONCURRENT_THREADS; i++)
		assert(pthread_create(&threads[i], NULL, concurrent_dispatch_thread,
			&state) == 0);
	for (i = 0; i < CONCURRENT_THREADS; i++)
		assert(pthread_join(threads[i], NULL) == 0);
	ok(state.errors == 0, "Concurrent dispatches all succeed");
	ok(state.calls == CONCURRENT_THREADS * CONCURRENT_ITERATIONS,
		"Concurrent dispatch invokes every callback");
	ok(state.max_active == 1 && state.active == 0,
		"Registry serializes concurrent callbacks");
	ok(lttng_ust_app_command_unregister(provider_b, COMMAND_CONCURRENT) == 0,
		"Concurrent callback unregisters");
}

struct ctl_server {
	int fd;
	int completion_fd;
	struct ustcomm_ust_msg received;
	struct ustcomm_ust_reply response;
	ssize_t received_len;
	ssize_t extra_len;
	int extra_errno;
};

static void *ctl_server_thread(void *userdata)
{
	struct ctl_server *server = userdata;
	uint8_t extra;

	server->received_len = recv(server->fd, &server->received,
		sizeof(server->received), MSG_WAITALL);
	assert(send(server->fd, &server->response, sizeof(server->response), 0) ==
		sizeof(server->response));
	assert(read(server->completion_fd, &extra, sizeof(extra)) == sizeof(extra));
	assert(close(server->completion_fd) == 0);
	errno = 0;
	server->extra_len = recv(server->fd, &extra, sizeof(extra), MSG_DONTWAIT);
	server->extra_errno = errno;
	return NULL;
}

static int ctl_exchange(const struct lttng_ust_abi_app_command *request,
		const struct lttng_ust_abi_app_command_reply *application_reply,
		int transport_ret, struct ctl_server *server,
		struct lttng_ust_abi_app_command_reply *reply)
{
	pthread_t thread;
	int sockets[2], completion[2];
	uint8_t done = 1;
	int ret;

	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	assert(pipe(completion) == 0);
	memset(server, 0, sizeof(*server));
	server->fd = sockets[1];
	server->completion_fd = completion[0];
	server->response.handle = LTTNG_UST_ABI_ROOT_HANDLE;
	server->response.cmd = LTTNG_UST_ABI_APP_COMMAND;
	server->response.ret_code = transport_ret;
	server->response.u.app_command_reply = *application_reply;
	assert(pthread_create(&thread, NULL, ctl_server_thread, server) == 0);
	ret = lttng_ust_ctl_app_command(sockets[0], request, reply);
	assert(write(completion[1], &done, sizeof(done)) == sizeof(done));
	assert(close(completion[1]) == 0);
	assert(pthread_join(thread, NULL) == 0);
	assert(close(sockets[0]) == 0);
	assert(close(sockets[1]) == 0);
	return ret;
}

static void test_ctl_wrapper(void)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply application_reply, reply;
	struct ctl_server server;
	uint8_t data[LTTNG_UST_APP_COMMAND_DATA_MAX_LEN];
	uint32_t i;
	int ret;

	for (i = 0; i < sizeof(data); i++)
		data[i] = (uint8_t) (i * 3);
	init_request(&request, provider_a, COMMAND_ECHO, data, sizeof(data));
	memset(&application_reply, 0, sizeof(application_reply));
	application_reply.version = LTTNG_UST_APP_COMMAND_VERSION;
	application_reply.application_status = 91;
	application_reply.data_len = sizeof(data);
	memcpy(application_reply.data, data, sizeof(data));
	ret = ctl_exchange(&request, &application_reply, LTTNG_UST_OK, &server,
		&reply);
	ok(ret == 0, "Control wrapper returns transport success for application status 91");
	ok(reply.application_status == 91 && reply.data_len == sizeof(data) &&
		!memcmp(reply.data, data, sizeof(data)),
		"Control wrapper returns application status and maximum-size data");
	ok(server.received_len == sizeof(server.received) &&
		server.received.handle == LTTNG_UST_ABI_ROOT_HANDLE &&
		server.received.cmd == LTTNG_UST_ABI_APP_COMMAND &&
		!memcmp(&server.received.u.app_command, &request, sizeof(request)),
		"Control wrapper sends the fixed request in the root command envelope");
	ok(server.extra_len == -1 &&
		(server.extra_errno == EAGAIN || server.extra_errno == EWOULDBLOCK),
		"Control wrapper sends no trailing request payload before completion");

	request.data_len = 3;
	memset(request.data + request.data_len, 0xa5,
		sizeof(request.data) - request.data_len);
	application_reply.data_len = 3;
	memset(application_reply.data + application_reply.data_len, 0x6d,
		sizeof(application_reply.data) - application_reply.data_len);
	ret = ctl_exchange(&request, &application_reply, LTTNG_UST_OK, &server,
		&reply);
	ok(ret == 0 && server.received.u.app_command.data_len == request.data_len &&
		!memcmp(server.received.u.app_command.data, request.data,
			request.data_len) &&
		bytes_are_zero(server.received.u.app_command.data + request.data_len,
			sizeof(request.data) - request.data_len),
		"Short request transmits exact payload and a zero tail");
	ok(reply.data_len == application_reply.data_len &&
		!memcmp(reply.data, application_reply.data, application_reply.data_len) &&
		bytes_are_zero(reply.data + application_reply.data_len,
			sizeof(reply.data) - application_reply.data_len),
		"Short reply returns exact payload and a zero tail");

	memset(&application_reply, 0, sizeof(application_reply));
	ret = ctl_exchange(&request, &application_reply, -LTTNG_UST_ERR_INVAL,
		&server, &reply);
	ok(ret == -LTTNG_UST_ERR_INVAL, "Control wrapper forwards the peer command error");
	ok(server.extra_len == -1 &&
		(server.extra_errno == EAGAIN || server.extra_errno == EWOULDBLOCK),
		"Peer-error exchange has no trailing request payload before completion");

	memset(&application_reply, 0, sizeof(application_reply));
	application_reply.version = LTTNG_UST_APP_COMMAND_VERSION + 1;
	ret = ctl_exchange(&request, &application_reply, LTTNG_UST_OK, &server,
		&reply);
	ok(ret == -EINVAL, "Control wrapper rejects an invalid reply version");

	application_reply.version = LTTNG_UST_APP_COMMAND_VERSION;
	application_reply.data_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	ret = ctl_exchange(&request, &application_reply, LTTNG_UST_OK, &server,
		&reply);
	ok(ret == -EINVAL, "Control wrapper rejects an oversized reply length");

	ok(lttng_ust_ctl_app_command(-1, NULL, &reply) == -EINVAL &&
		lttng_ust_ctl_app_command(-1, &request, NULL) == -EINVAL,
		"Control wrapper rejects NULL arguments");
	request.version++;
	ok(lttng_ust_ctl_app_command(-1, &request, &reply) == -EINVAL,
		"Control wrapper rejects an invalid request version before sending");
	request.version--;
	request.data_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	ok(lttng_ust_ctl_app_command(-1, &request, &reply) == -EINVAL,
		"Control wrapper rejects an oversized request before sending");
}

int main(void)
{
	plan_no_plan();

	test_envelopes_and_empty_registry();
	test_registry_and_payloads();
	test_listener_lock_window();
	test_self_modification();
	test_external_unregister_waits();
	test_concurrent_dispatch();
	test_ctl_wrapper();

	return exit_status();
}
