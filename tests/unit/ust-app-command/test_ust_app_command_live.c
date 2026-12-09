/*
 * SPDX-License-Identifier: LGPL-2.1-only
 */

#include <assert.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <lttng/ust-app-command.h>
#include <lttng/ust-ctl.h>
#include <lttng/ust-error.h>

#include "common/ustcomm.h"
#include "tap.h"

DEFINE_LTTNG_UST_SIGBUS_STATE();

#define COMMAND_ECHO		1
#define COMMAND_BLOCK		2
#define COMMAND_SELF_FORK	3
#define COMMAND_CHILD		4
#define COMMAND_UNKNOWN		5
#define COMMAND_BAD_REPLY	6
#define COMMAND_TEMP		7
#define MAX_GENERATIONS		4

static const uint8_t provider_id[LTTNG_UST_APP_COMMAND_PROVIDER_ID_LEN] = {
	0x10, 0x32, 0x54, 0x76, 0x98, 0xba, 0xdc, 0xfe,
	0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01,
};

typedef int (*register_fn)(const uint8_t *, uint32_t,
		lttng_ust_app_command_callback, void *);
typedef int (*unregister_fn)(const uint8_t *, uint32_t);
typedef pid_t (*wrapped_fork_fn)(void);
typedef void (*init_thread_fn)(void);

static register_fn app_register;
static unregister_fn app_unregister;
static wrapped_fork_fn wrapped_fork;
static init_thread_fn app_init_thread;
static __thread int (*next_mutex_lock)(pthread_mutex_t *);

struct fake_server {
	int listen_fd;
	pthread_t thread;
	pthread_mutex_t mutex;
	pthread_cond_t cond;
	int cmd_fds[MAX_GENERATIONS];
	int notify_fds[MAX_GENERATIONS];
	int generations;
	char socket_path[PATH_MAX];
};

static void init_request(struct lttng_ust_abi_app_command *request,
		uint32_t command_id, const uint8_t *data, uint32_t data_len)
{
	memset(request, 0, sizeof(*request));
	request->version = LTTNG_UST_APP_COMMAND_VERSION;
	request->command_id = command_id;
	request->data_len = data_len;
	memcpy(request->provider_id, provider_id, sizeof(request->provider_id));
	assert(data_len <= sizeof(request->data));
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

static ssize_t read_full(int fd, void *data, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t ret = read(fd, (char *) data + done, len - done);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0)
			return ret;
		done += ret;
	}
	return done;
}

static ssize_t write_full(int fd, const void *data, size_t len)
{
	size_t done = 0;

	while (done < len) {
		ssize_t ret = write(fd, (const char *) data + done, len - done);

		if (ret < 0 && errno == EINTR)
			continue;
		if (ret <= 0)
			return ret;
		done += ret;
	}
	return done;
}

static int send_app_msg(int fd, struct ustcomm_ust_msg *msg)
{
	return write_full(fd, msg, sizeof(*msg)) == sizeof(*msg) ? 0 : -1;
}

static int recv_app_reply(int fd, struct ustcomm_ust_reply *reply,
		uint32_t expected_handle, uint32_t expected_cmd)
{
	memset(reply, 0, sizeof(*reply));
	if (read_full(fd, reply, sizeof(*reply)) != sizeof(*reply))
		return -EIO;
	if (reply->handle != expected_handle || reply->cmd != expected_cmd)
		return -EINVAL;
	return reply->ret_code;
}

static int send_app_cmd(int fd, struct ustcomm_ust_msg *msg,
		struct ustcomm_ust_reply *reply)
{
	if (send_app_msg(fd, msg))
		return -EIO;
	return recv_app_reply(fd, reply, msg->handle, msg->cmd);
}

static int accept_registration(int fd, enum lttng_ust_ctl_socket_type expected)
{
	struct lttng_ust_ctl_reg_msg reg;
	ssize_t len;

	len = read_full(fd, &reg, sizeof(reg));
	assert(len == sizeof(reg));
	assert(reg.magic == LTTNG_UST_ABI_COMM_MAGIC);
	assert(reg.socket_type == expected);
	return 0;
}

static void send_register_done(int fd)
{
	struct ustcomm_ust_msg msg;
	struct ustcomm_ust_reply reply;
	int ret;

	memset(&msg, 0, sizeof(msg));
	msg.handle = LTTNG_UST_ABI_ROOT_HANDLE;
	msg.cmd = LTTNG_UST_ABI_REGISTER_DONE;
	ret = send_app_cmd(fd, &msg, &reply);
	assert(ret == 0);
}

static void *server_thread(void *userdata)
{
	struct fake_server *server = userdata;

	for (;;) {
		int cmd_fd, notify_fd, generation;

		cmd_fd = accept(server->listen_fd, NULL, NULL);
		assert(cmd_fd >= 0);
		accept_registration(cmd_fd, LTTNG_UST_CTL_SOCKET_CMD);
		notify_fd = accept(server->listen_fd, NULL, NULL);
		assert(notify_fd >= 0);
		accept_registration(notify_fd, LTTNG_UST_CTL_SOCKET_NOTIFY);
		send_register_done(cmd_fd);

		assert(pthread_mutex_lock(&server->mutex) == 0);
		generation = server->generations++;
		assert(generation < MAX_GENERATIONS);
		server->cmd_fds[generation] = cmd_fd;
		server->notify_fds[generation] = notify_fd;
		assert(pthread_cond_broadcast(&server->cond) == 0);
		assert(pthread_mutex_unlock(&server->mutex) == 0);
	}
	return NULL;
}

static void server_start(struct fake_server *server, const char *socket_path)
{
	struct sockaddr_un address;
	int ret;

	memset(server, 0, sizeof(*server));
	server->listen_fd = -1;
	assert(pthread_mutex_init(&server->mutex, NULL) == 0);
	assert(pthread_cond_init(&server->cond, NULL) == 0);
	ret = snprintf(server->socket_path, sizeof(server->socket_path), "%s",
		socket_path);
	assert(ret > 0 && (size_t) ret < sizeof(server->socket_path));
	assert(strlen(server->socket_path) < sizeof(address.sun_path));
	server->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
	assert(server->listen_fd >= 0);
	memset(&address, 0, sizeof(address));
	address.sun_family = AF_UNIX;
	strcpy(address.sun_path, server->socket_path);
	assert(bind(server->listen_fd, (struct sockaddr *) &address,
		sizeof(address)) == 0);
	assert(listen(server->listen_fd, 10) == 0);
	assert(pthread_create(&server->thread, NULL, server_thread, server) == 0);
}

static int server_cmd_fd(struct fake_server *server, int generation)
{
	struct timeval timeout = { .tv_sec = 5 };
	struct timespec deadline;
	int fd, wait_ret = 0;

	assert(clock_gettime(CLOCK_REALTIME, &deadline) == 0);
	deadline.tv_sec += 5;
	assert(pthread_mutex_lock(&server->mutex) == 0);
	while (server->generations <= generation && !wait_ret)
		wait_ret = pthread_cond_timedwait(&server->cond, &server->mutex,
			&deadline);
	if (wait_ret == ETIMEDOUT) {
		assert(pthread_mutex_unlock(&server->mutex) == 0);
		ok(0, "Timed out waiting for listener generation %d", generation);
		assert(wait_ret != ETIMEDOUT);
	}
	assert(wait_ret == 0);
	fd = server->cmd_fds[generation];
	assert(pthread_mutex_unlock(&server->mutex) == 0);
	assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
		sizeof(timeout)) == 0);
	assert(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
		sizeof(timeout)) == 0);
	return fd;
}

static void server_stop(struct fake_server *server)
{
	int i;

	assert(pthread_cancel(server->thread) == 0);
	assert(pthread_join(server->thread, NULL) == 0);
	assert(close(server->listen_fd) == 0);
	for (i = 0; i < server->generations; i++) {
		assert(close(server->cmd_fds[i]) == 0);
		assert(close(server->notify_fds[i]) == 0);
	}
	assert(pthread_cond_destroy(&server->cond) == 0);
	assert(pthread_mutex_destroy(&server->mutex) == 0);
}

static int32_t echo_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	(void) userdata;
	assert(version == LTTNG_UST_APP_COMMAND_VERSION);
	assert(data_len <= reply_capacity);
	memset(reply_data, 0xcc, reply_capacity);
	if (data_len)
		memcpy(reply_data, data, data_len);
	*reply_len = data_len;
	return 37;
}

static int32_t child_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	(void) userdata;
	assert(version == LTTNG_UST_APP_COMMAND_VERSION);
	assert(data_len == 1 && reply_capacity >= 1);
	reply_data[0] = data[0];
	*reply_len = 1;
	return 62;
}

static int32_t bad_reply_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	(void) version;
	(void) data;
	(void) data_len;
	(void) userdata;
	memset(reply_data, 0xa5, reply_capacity);
	*reply_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	return 0;
}

static int send_raw_message(int fd, uint32_t handle, uint32_t command,
		const struct lttng_ust_abi_app_command *request,
		struct ustcomm_ust_reply *reply)
{
	struct ustcomm_ust_msg msg;
	int ret;

	memset(&msg, 0, sizeof(msg));
	msg.handle = handle;
	msg.cmd = command;
	if (request) {
		msg.u.app_command.version = request->version;
		msg.u.app_command.command_id = request->command_id;
		msg.u.app_command.data_len = request->data_len;
		memcpy(msg.u.app_command.provider_id, request->provider_id,
			sizeof(msg.u.app_command.provider_id));
		if (request->data_len <= sizeof(request->data) && request->data_len) {
			memcpy(msg.u.app_command.data, request->data, request->data_len);
		}
	}
	ret = send_app_msg(fd, &msg);
	assert(ret == 0);
	return recv_app_reply(fd, reply, handle, command);
}

static int check_echo(int fd, const char *description)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	uint8_t data[] = { 0x00, 0xa5, 0x5a, 0xff };
	int ret;

	init_request(&request, COMMAND_ECHO, data, sizeof(data));
	ret = lttng_ust_ctl_app_command(fd, &request, &reply);
	ok(ret == 0 && reply.application_status == 37 &&
		reply.data_len == sizeof(data) &&
		!memcmp(reply.data, data, sizeof(data)) &&
		bytes_are_zero(reply.data + sizeof(data),
			sizeof(reply.data) - sizeof(data)),
		"%s", description);
	return ret;
}

static int check_child_command(int fd)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;
	uint8_t data = 0x6d;
	int ret;

	init_request(&request, COMMAND_CHILD, &data, 1);
	ret = lttng_ust_ctl_app_command(fd, &request, &reply);
	return ret == 0 && reply.application_status == 62 &&
		reply.data_len == 1 && reply.data[0] == data;
}

static void test_wire_errors(int fd)
{
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply app_reply;
	struct ustcomm_ust_reply reply;
	int ret;

	init_request(&request, COMMAND_ECHO, NULL, 0);
	ret = lttng_ust_ctl_app_command(fd, &request, &app_reply);
	ok(ret == -LTTNG_UST_ERR_NOSYS,
		"Real listener maps an empty registry to ENOSYS");

	assert(app_register(provider_id, COMMAND_ECHO, echo_callback, NULL) == 0);
	check_echo(fd, "Real listener returns exact data and a zero tail");

	init_request(&request, COMMAND_UNKNOWN, NULL, 0);
	ret = send_raw_message(fd, LTTNG_UST_ABI_ROOT_HANDLE,
		LTTNG_UST_ABI_APP_COMMAND, &request, &reply);
	ok(ret == -LTTNG_UST_ERR_NOENT &&
		reply.u.app_command_reply.data_len == 0 &&
		bytes_are_zero(reply.u.app_command_reply.data,
			sizeof(reply.u.app_command_reply.data)),
		"Real listener reports an unmatched registration with zero data");

	request.version++;
	ret = send_raw_message(fd, LTTNG_UST_ABI_ROOT_HANDLE,
		LTTNG_UST_ABI_APP_COMMAND, &request, &reply);
	ok(ret == -LTTNG_UST_ERR_INVAL &&
		reply.u.app_command_reply.data_len == 0 &&
		bytes_are_zero(reply.u.app_command_reply.data,
			sizeof(reply.u.app_command_reply.data)),
		"Real listener rejects invalid versions and returns zero data");
	request.version--;
	request.data_len = LTTNG_UST_APP_COMMAND_DATA_MAX_LEN + 1;
	ret = send_raw_message(fd, LTTNG_UST_ABI_ROOT_HANDLE,
		LTTNG_UST_ABI_APP_COMMAND, &request, &reply);
	ok(ret == -LTTNG_UST_ERR_INVAL &&
		reply.u.app_command_reply.data_len == 0 &&
		bytes_are_zero(reply.u.app_command_reply.data,
			sizeof(reply.u.app_command_reply.data)),
		"Real listener rejects oversized requests and returns zero data");
	ret = send_raw_message(fd, LTTNG_UST_ABI_ROOT_HANDLE, 0x48, NULL, &reply);
	ok(ret == -LTTNG_UST_ERR_INVAL,
		"Real root operation maps an unknown opcode to INVAL");

	assert(app_register(provider_id, COMMAND_BAD_REPLY, bad_reply_callback,
		NULL) == 0);
	init_request(&request, COMMAND_BAD_REPLY, NULL, 0);
	ret = send_raw_message(fd, LTTNG_UST_ABI_ROOT_HANDLE,
		LTTNG_UST_ABI_APP_COMMAND, &request, &reply);
	ok(ret == -LTTNG_UST_ERR_INVAL &&
		reply.u.app_command_reply.data_len == 0 &&
		bytes_are_zero(reply.u.app_command_reply.data,
			sizeof(reply.u.app_command_reply.data)),
		"Real listener rejects oversized callback data and returns zero bytes");
	assert(app_unregister(provider_id, COMMAND_BAD_REPLY) == 0);
}

static void test_failed_fork(int fd)
{
	struct rlimit old_limit, test_limit;
	pid_t pid;
	int fork_errno, status;

	assert(getrlimit(RLIMIT_NPROC, &old_limit) == 0);
	test_limit = old_limit;
	test_limit.rlim_cur = 0;
	assert(setrlimit(RLIMIT_NPROC, &test_limit) == 0);
	errno = 0;
	pid = wrapped_fork();
	fork_errno = errno;
	assert(setrlimit(RLIMIT_NPROC, &old_limit) == 0);
	if (pid == 0)
		_exit(0);
	if (pid > 0)
		assert(waitpid(pid, &status, 0) == pid);
	ok(pid == -1 && fork_errno == EAGAIN,
		"Supported fork wrapper reports a real fork failure");
	ok(app_register(provider_id, COMMAND_TEMP, echo_callback, NULL) == 0 &&
		app_unregister(provider_id, COMMAND_TEMP) == 0,
		"Registry operations succeed after failed fork cleanup");
	check_echo(fd, "Real listener dispatches after failed fork cleanup");
}

static sem_t external_callback_entered;
static sem_t external_callback_release;
static sem_t external_fork_returned;
static pid_t external_child_pid;

static int32_t external_blocking_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	(void) userdata;
	*reply_len = 0;
	assert(sem_post(&external_callback_entered) == 0);
	assert(sem_wait(&external_callback_release) == 0);
	return 51;
}

struct external_state {
	sem_t lock_attempted;
	int trylock_ret;
	int fd;
	int to_parent[2];
	int from_parent[2];
	int command_ret;
	int command_status;
	int child_register_ret;
	int child_unregister_ret;
};

static __thread struct external_state *external_lock_probe;

int pthread_mutex_lock(pthread_mutex_t *mutex)
{
	struct external_state *state = external_lock_probe;

	if (!next_mutex_lock) {
		next_mutex_lock = (int (*)(pthread_mutex_t *)) dlsym(RTLD_NEXT,
			"pthread_mutex_lock");
	}
	assert(next_mutex_lock);
	if (state) {
		external_lock_probe = NULL;
		state->trylock_ret = pthread_mutex_trylock(mutex);
		if (!state->trylock_ret)
			assert(pthread_mutex_unlock(mutex) == 0);
		assert(sem_post(&state->lock_attempted) == 0);
	}
	return next_mutex_lock(mutex);
}

static void *external_command_thread(void *userdata)
{
	struct external_state *state = userdata;
	struct lttng_ust_abi_app_command request;
	struct lttng_ust_abi_app_command_reply reply;

	init_request(&request, COMMAND_BLOCK, NULL, 0);
	state->command_ret = lttng_ust_ctl_app_command(state->fd, &request, &reply);
	state->command_status = reply.application_status;
	return NULL;
}

static void external_child(struct external_state *state)
{
	uint8_t ack;

	assert(close(state->to_parent[0]) == 0);
	assert(close(state->from_parent[1]) == 0);
	state->child_register_ret = app_register(provider_id, COMMAND_CHILD,
		child_callback, NULL);
	assert(write_full(state->to_parent[1], &state->child_register_ret,
		sizeof(state->child_register_ret)) == sizeof(state->child_register_ret));
	assert(read_full(state->from_parent[0], &ack, sizeof(ack)) == sizeof(ack));
	state->child_unregister_ret = app_unregister(provider_id, COMMAND_CHILD);
	assert(write_full(state->to_parent[1], &state->child_unregister_ret,
		sizeof(state->child_unregister_ret)) == sizeof(state->child_unregister_ret));
	_exit(0);
}

static void *external_fork_thread(void *userdata)
{
	struct external_state *state = userdata;
	pid_t pid;

	app_init_thread();
	external_lock_probe = state;
	pid = wrapped_fork();
	external_lock_probe = NULL;
	if (pid == 0)
		external_child(state);
	external_child_pid = pid;
	assert(sem_post(&external_fork_returned) == 0);
	return NULL;
}

static void test_external_fork(int fd, struct fake_server *server)
{
	struct external_state state;
	pthread_t command_thread, fork_thread;
	int child_fd, status;
	pid_t wait_ret;

	memset(&state, 0, sizeof(state));
	assert(sem_init(&state.lock_attempted, 0, 0) == 0);
	assert(pipe(state.to_parent) == 0);
	assert(pipe(state.from_parent) == 0);
	assert(app_register(provider_id, COMMAND_BLOCK, external_blocking_callback,
		NULL) == 0);
	state.fd = fd;
	assert(pthread_create(&command_thread, NULL, external_command_thread,
		&state) == 0);
	assert(sem_wait(&external_callback_entered) == 0);
	assert(pthread_create(&fork_thread, NULL, external_fork_thread,
		&state) == 0);
	assert(sem_wait(&state.lock_attempted) == 0);
	ok(state.trylock_ret == EBUSY,
		"External fork contends for the registry mutex before callback release");
	ok(sem_trywait(&external_fork_returned) == -1 && errno == EAGAIN,
		"External fork does not complete while its callback is active");
	assert(sem_post(&external_callback_release) == 0);
	assert(sem_wait(&external_fork_returned) == 0);
	assert(pthread_join(command_thread, NULL) == 0);
	ok(state.command_ret == 0 && state.command_status == 51,
		"Blocked listener command completes during external fork");
	assert(external_child_pid > 0);
	child_fd = server_cmd_fd(server, 1);
	assert(read_full(state.to_parent[0], &state.child_register_ret,
		sizeof(state.child_register_ret)) == sizeof(state.child_register_ret));
	ok(state.child_register_ret == 0,
		"External-fork child registers a callback");
	ok(check_child_command(child_fd),
		"External-fork child dispatches through its reconnected listener");
	assert(write_full(state.from_parent[1], "A", 1) == 1);
	assert(read_full(state.to_parent[0], &state.child_unregister_ret,
		sizeof(state.child_unregister_ret)) == sizeof(state.child_unregister_ret));
	ok(state.child_unregister_ret == 0,
		"External-fork child unregisters its callback");
	wait_ret = waitpid(external_child_pid, &status, 0);
	assert(wait_ret == external_child_pid);
	ok(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"External-fork child exits cleanly");
	assert(pthread_join(fork_thread, NULL) == 0);
	assert(close(state.to_parent[0]) == 0);
	assert(close(state.to_parent[1]) == 0);
	assert(close(state.from_parent[0]) == 0);
	assert(close(state.from_parent[1]) == 0);
	assert(sem_destroy(&state.lock_attempted) == 0);
	check_echo(fd, "Parent dispatches after external fork");
	assert(app_unregister(provider_id, COMMAND_BLOCK) == 0);
}

static sem_t self_parent_returned;
static pid_t self_child_pid;

struct self_state {
	int to_parent[2];
	int from_parent[2];
};

static void *self_child_worker(void *userdata)
{
	struct self_state *state = userdata;
	uint8_t ack;
	int ret;

	ret = app_register(provider_id, COMMAND_CHILD, child_callback, NULL);
	assert(write_full(state->to_parent[1], &ret, sizeof(ret)) == sizeof(ret));
	assert(read_full(state->from_parent[0], &ack, sizeof(ack)) == sizeof(ack));
	ret = app_unregister(provider_id, COMMAND_CHILD);
	assert(write_full(state->to_parent[1], &ret, sizeof(ret)) == sizeof(ret));
	_exit(0);
	return NULL;
}

static int32_t self_fork_callback(uint32_t version, const uint8_t *data,
		uint32_t data_len, uint8_t *reply_data, uint32_t reply_capacity,
		uint32_t *reply_len, void *userdata)
{
	struct self_state *state = userdata;
	pthread_t worker;
	pid_t pid;

	(void) version;
	(void) data;
	(void) data_len;
	(void) reply_data;
	(void) reply_capacity;
	*reply_len = 0;
	pid = wrapped_fork();
	if (pid == 0) {
		assert(close(state->to_parent[0]) == 0);
		assert(close(state->from_parent[1]) == 0);
		if (pthread_create(&worker, NULL, self_child_worker, state))
			_exit(2);
		return 44;
	}
	self_child_pid = pid;
	assert(sem_post(&self_parent_returned) == 0);
	return 44;
}

static void test_self_fork(int fd, struct fake_server *server)
{
	struct self_state state;
	struct lttng_ust_abi_app_command request;
	struct ustcomm_ust_reply reply;
	int child_fd, status, child_ret;
	pid_t wait_ret;

	memset(&state, 0, sizeof(state));
	assert(pipe(state.to_parent) == 0);
	assert(pipe(state.from_parent) == 0);
	assert(app_register(provider_id, COMMAND_SELF_FORK, self_fork_callback,
		&state) == 0);
	init_request(&request, COMMAND_SELF_FORK, NULL, 0);
	assert(send_app_msg(fd, &(struct ustcomm_ust_msg) {
		.handle = LTTNG_UST_ABI_ROOT_HANDLE,
		.cmd = LTTNG_UST_ABI_APP_COMMAND,
		.u.app_command = request,
	}) == 0);
	assert(recv_app_reply(fd, &reply, LTTNG_UST_ABI_ROOT_HANDLE,
		LTTNG_UST_ABI_APP_COMMAND) == 0);
	ok(reply.u.app_command_reply.application_status == 44,
		"Self-fork parent completes the original callback without a stale child reply");
	assert(sem_wait(&self_parent_returned) == 0);
	assert(self_child_pid > 0);
	child_fd = server_cmd_fd(server, 2);
	assert(read_full(state.to_parent[0], &child_ret, sizeof(child_ret)) ==
		sizeof(child_ret));
	ok(child_ret == 0, "Self-fork child registers a callback");
	ok(check_child_command(child_fd),
		"Self-fork child dispatches through its reconnected listener");
	assert(write_full(state.from_parent[1], "A", 1) == 1);
	assert(read_full(state.to_parent[0], &child_ret, sizeof(child_ret)) ==
		sizeof(child_ret));
	ok(child_ret == 0, "Self-fork child unregisters its callback");
	wait_ret = waitpid(self_child_pid, &status, 0);
	assert(wait_ret == self_child_pid);
	ok(WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"Self-fork child exits cleanly");
	assert(close(state.to_parent[0]) == 0);
	assert(close(state.to_parent[1]) == 0);
	assert(close(state.from_parent[0]) == 0);
	assert(close(state.from_parent[1]) == 0);
	check_echo(fd, "Parent dispatches after callback-initiated fork");
	assert(app_unregister(provider_id, COMMAND_SELF_FORK) == 0);
}

int main(void)
{
	struct fake_server server;
	void *ust_handle, *fork_handle;
	char temp_dir[] = "/tmp/opencode/lttng-ust-live-XXXXXX";
	char home_dir[PATH_MAX], socket_path[PATH_MAX];
	int fd, ret;

	plan_no_plan();
	assert(mkdtemp(temp_dir) != NULL);
	ret = snprintf(home_dir, sizeof(home_dir), "%s/.lttng", temp_dir);
	assert(ret > 0 && (size_t) ret < sizeof(home_dir));
	assert(mkdir(home_dir, 0700) == 0);
	ret = snprintf(socket_path, sizeof(socket_path), "%s/%s", home_dir,
		LTTNG_UST_SOCK_FILENAME);
	assert(ret > 0 && (size_t) ret < sizeof(socket_path));
	assert(setenv("LTTNG_HOME", temp_dir, 1) == 0);
	assert(setenv("LTTNG_UST_REGISTER_TIMEOUT", "2000", 1) == 0);
	server_start(&server, socket_path);

	ust_handle = dlopen(LTTNG_UST_TEST_LIBDIR "/lttng-ust/.libs/liblttng-ust.so",
		RTLD_NOW | RTLD_GLOBAL | RTLD_NODELETE);
	assert(ust_handle != NULL);
	fork_handle = dlopen(LTTNG_UST_TEST_LIBDIR
		"/lttng-ust-fork/.libs/liblttng-ust-fork.so",
		RTLD_NOW | RTLD_GLOBAL | RTLD_NODELETE);
	assert(fork_handle != NULL);
	app_register = (register_fn) dlsym(ust_handle,
		"lttng_ust_app_command_register");
	app_unregister = (unregister_fn) dlsym(ust_handle,
		"lttng_ust_app_command_unregister");
	wrapped_fork = (wrapped_fork_fn) dlsym(fork_handle, "fork");
	app_init_thread = (init_thread_fn) dlsym(ust_handle, "lttng_ust_init_thread");
	assert(app_register && app_unregister && wrapped_fork && app_init_thread);
	fd = server_cmd_fd(&server, 0);
	assert(sem_init(&external_callback_entered, 0, 0) == 0);
	assert(sem_init(&external_callback_release, 0, 0) == 0);
	assert(sem_init(&external_fork_returned, 0, 0) == 0);
	assert(sem_init(&self_parent_returned, 0, 0) == 0);

	test_wire_errors(fd);
	test_failed_fork(fd);
	test_external_fork(fd, &server);
	test_self_fork(fd, &server);

	assert(app_unregister(provider_id, COMMAND_ECHO) == 0);
	assert(sem_destroy(&external_callback_entered) == 0);
	assert(sem_destroy(&external_callback_release) == 0);
	assert(sem_destroy(&external_fork_returned) == 0);
	assert(sem_destroy(&self_parent_returned) == 0);
	server_stop(&server);
	assert(unlink(socket_path) == 0);
	assert(rmdir(home_dir) == 0);
	assert(rmdir(temp_dir) == 0);
	return exit_status();
}
