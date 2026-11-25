#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE 1

/* Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: BSD-3-Clause-Clear
 */
/* QCOM VM CPU Frequency Driver test — see test_vm_cpufreq.c for usage */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <stdint.h>
#include <inttypes.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>
#include <stdarg.h>
#include <getopt.h>
#include <glob.h>
#include <ftw.h>
#include <arpa/inet.h>

/* tid() - kernel TID used to correlate trace markers with ftrace events */
static inline pid_t tid(void)
{
	return (pid_t)syscall(SYS_gettid);
}

static int trace_marker_fd = -1;
/*
 * trace_marker_lock protects trace_marker_fd and serializes it against
 * close(): trace_mark() holds the read side for the full write(), and
 * trace_mark_cleanup() holds the write side across both clearing the fd
 * and closing it, so close() can never run concurrently with a write()
 * that is still using the old fd value.
 */
static pthread_rwlock_t trace_marker_lock = PTHREAD_RWLOCK_INITIALIZER;

static void trace_mark_init(void)
{
	int fd;

	fd = open("/sys/kernel/debug/tracing/instances/qcom_vm_cpufreq/trace_marker",
		  O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		fd = open("/sys/kernel/tracing/instances/qcom_vm_cpufreq/trace_marker",
			  O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		fd = open("/sys/kernel/debug/tracing/trace_marker",
			  O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		fd = open("/sys/kernel/tracing/trace_marker",
			  O_WRONLY | O_CLOEXEC);

	pthread_rwlock_wrlock(&trace_marker_lock);
	trace_marker_fd = fd;
	pthread_rwlock_unlock(&trace_marker_lock);
}

static void trace_mark_cleanup(void)
{
	int fd_to_close;

	pthread_rwlock_wrlock(&trace_marker_lock);
	fd_to_close = trace_marker_fd;
	trace_marker_fd = -1;
	if (fd_to_close >= 0)
		close(fd_to_close);
	pthread_rwlock_unlock(&trace_marker_lock);
}

static void trace_mark(const char *fmt, ...)
	__attribute__((format(printf, 1, 2)));

static void trace_mark(const char *fmt, ...)
{
	char buf[512]; /* 512 gives headroom for long paths/names without truncation */
	va_list ap;
	int len;
	int fd;

	pthread_rwlock_rdlock(&trace_marker_lock);

	fd = trace_marker_fd;
	if (fd < 0) {
		pthread_rwlock_unlock(&trace_marker_lock);
		return;
	}

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	/* Strict truncation and error checking for scanner compliance */
	if (len < 0 || (size_t)len >= sizeof(buf)) {
		pthread_rwlock_unlock(&trace_marker_lock);
		return;
	}

	/* trace is best-effort; ignore partial writes and errors */
	{ ssize_t r = write(fd, buf, (size_t)len); (void)r; }

	pthread_rwlock_unlock(&trace_marker_lock);
}

/* Include the UAPI header */
#include <uapi/misc/qcom_vm_cpufreq.h>

#define COLOR_RED     "\033[0;31m"
#define COLOR_GREEN   "\033[0;32m"
#define COLOR_YELLOW  "\033[0;33m"
#define COLOR_BLUE    "\033[0;34m"
#define COLOR_CYAN    "\033[0;36m"
#define COLOR_RESET   "\033[0m"

#define MAX_THREADS        10

/*
 * Default transition latency fallback (microseconds) — matches the driver-side
 * DEFAULT_TRANSITION_LATENCY_US in qcom_vm_cpufreq.c.
 */
#define DEFAULT_TRANSITION_LATENCY_US 10000

/* Test result tracking */
static int tests_passed;
static int tests_failed;
static int tests_skipped;
static pthread_mutex_t result_mutex = PTHREAD_MUTEX_INITIALIZER;

/* Global test configuration */
static int  g_iterations = 50;   /* configurable via argv[2] */
static int  g_domain_id;         /* set once in main(), read by thread functions */
static char g_dev_path[256];
static int g_policy_cpu = -1;
static int g_exclusive; /* -x: caller has stopped other frequency/thermal writers */
static uint32_t g_num_levels;
static uint32_t g_min_level;
static uint32_t g_max_level;
static uint32_t g_level_freqs[MAX_PERF_LEVELS]; /* kHz for each level index, from CPU_PERF_LEVELS_GET_AVAILABLE */

/*
 * Floor level detected before any test runs — the lowest level the driver
 * can apply given that external clients (e.g. vhost-user-scmi) may hold a
 * concurrent vote. The driver aggregates max(all_votes), so no test can
 * lower the firmware below this floor by issuing a SET ioctl alone.
 * Thermal cap tests are exempt: the cap path uses min_t() which overrides
 * all client votes including the external floor.
 */
static uint32_t g_floor_level;

/*
 * g_transition_latency_us - per-domain transition latency in microseconds.
 * Populated from CPU_PERF_TRANSITION_LATENCY_GET during init.  Used by
 * ioctl_wait_gap() to pace SET/GET calls so the hardware always has at
 * least this much time between consecutive SCMI requests.
 */
static uint32_t g_transition_latency_us;

/* Forward-declare: defined below in "Test helpers" section. */
static uint64_t get_time_us(void);

/*
 * ioctl_wait_gap - enforce a minimum gap of g_transition_latency_us between
 * consecutive SET or GET ioctl calls.
 *
 * Tracks the last call time in a thread-local variable so concurrent test
 * threads each maintain their own pacing without shared-state races.
 * Call once immediately before issuing the ioctl.
 */
static void ioctl_wait_gap(void)
{
	static __thread uint64_t tls_last_ioctl_end_us;
	uint64_t now, elapsed, gap;

	if (!g_transition_latency_us)
		return;

	now     = get_time_us();
	elapsed = now - tls_last_ioctl_end_us;
	gap     = g_transition_latency_us;

	if (tls_last_ioctl_end_us != 0 && elapsed < gap) {
		/* usleep expects microseconds; add 1 µs margin for scheduler jitter */
		usleep((useconds_t)(gap - elapsed + 1));
	}

	/*
	 * Stamp AFTER the wait so the next call measures the gap from the
	 * point this ioctl is about to be issued. The driver's rate limiter
	 * measures from the END of the last successful freq_set
	 * (cluster->last_freq_change = end_time), so callers that pace SET
	 * calls must also account for the SCMI call duration; see
	 * settle_after_set() which adds the post-SET settle delay.
	 */
	tls_last_ioctl_end_us = get_time_us();
}

/*
 * settle_after_set - block long enough for a just-issued CPU_PERF_LEVEL_SET to
 * be applied by firmware and become observable via CPU_PERF_LEVEL_GET.
 *
 * The driver issues a synchronous SCMI freq_set, but firmware needs time to
 * actually transition and for a subsequent freq_get to reflect the new level
 * (observed empirically as ~1-2 ms of stale reads after the SET returns, far
 * longer than the 30 us rate-limit window). Call this immediately after a
 * successful SET and before the first GET/poll so readback is not racing the
 * in-flight transition. Uses a generous multiple of the transition latency
 * with a sane floor.
 */
static void settle_after_set(void)
{
	uint64_t settle_us = g_transition_latency_us;

	/* At least 2 ms; otherwise 8x the advertised transition latency. */
	if (settle_us < 250)
		settle_us = 2000;
	else
		settle_us *= 8;

	usleep((useconds_t)settle_us);
}

/*
 * adjusted_level - return max(target, g_floor_level).
 * Use this instead of a raw target level when checking that an ioctl-driven
 * SET reached its intended level: the expected outcome is the highest of the
 * requested level and the external floor.
 */
static uint32_t adjusted_level(uint32_t target)
{
	return target > g_floor_level ? target : g_floor_level;
}

typedef struct {
	int thread_id;
	int iterations;
	int success_count;
	int fail_count;
	const struct stress_thermal *thermal;
} thread_data_t;

/* =========================================================================
 * Forward declarations — functions called before their definition site.
 * ========================================================================= */
static int get_current_level(int fd, uint32_t *level);
static int write_thermal_attr(const char *base_path, const char *attr,
			       unsigned int value);
static int ioctl_get_available(int fd, struct cpu_perf_levels_available *avail);
static int run_random_set_loop(const char *fn_name, int worker_id,
			        thread_data_t *data);
static int find_thermal_cooling_device(int domain_id, char *base_path,
				        size_t base_path_sz);
static int read_thermal_uint(const char *base_path, const char *attr,
			      unsigned int *value);
static int open_clients(const char *dev_path, int *fds, int num_clients,
		        const char *error_msg);
static int init_device(int domain_id);
static int read_sysfs_attr(const char *path, char *buf, size_t bufsz);
static int parse_uint_strict(const char *buf, unsigned int *value);
static int parse_int_strict(const char *buf, int *value);
static int domain_cluster_online(int domain_id);
static void test_sticky_close_holds_level(const char *dev_path);
static void test_set_get_roundtrip_all_levels(int fd);
static int restore_thermal_state(const char *base_path, unsigned int state);
static void thermal_write_error(const char *msg);
static int policy_attr_path(char *path, size_t size, const char *attr);

/* =========================================================================
 * Test helpers
 * ========================================================================= */

static uint64_t get_time_us(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ULL + ts.tv_nsec / 1000;
}

static void test_record_result(int passed, const char *msg)
{
	int lock_ret;

	lock_ret = pthread_mutex_lock(&result_mutex);
	if (lock_ret != 0) {
		fprintf(stderr, COLOR_RED
			"  ! ERROR: pthread_mutex_lock failed: %s\n"
			COLOR_RESET, strerror(lock_ret));
		if (passed)
			printf(COLOR_GREEN "  ✓ PASS: %s\n" COLOR_RESET, msg);
		else
			printf(COLOR_RED "  ✗ FAIL: %s\n" COLOR_RESET, msg);
		return;
	}

	if (passed < 0) {
		printf(COLOR_YELLOW "  - SKIP: %s\n" COLOR_RESET, msg);
		tests_skipped++;
	} else if (passed) {
		printf(COLOR_GREEN "  ✓ PASS: %s\n" COLOR_RESET, msg);
		tests_passed++;
	} else {
		printf(COLOR_RED "  ✗ FAIL: %s\n" COLOR_RESET, msg);
		tests_failed++;
	}

	lock_ret = pthread_mutex_unlock(&result_mutex);
	if (lock_ret != 0) {
		fprintf(stderr, COLOR_RED
			"  ! ERROR: pthread_mutex_unlock failed: %s\n"
			COLOR_RESET, strerror(lock_ret));
	}
}

#define TEST_START(name) \
	do { \
		printf(COLOR_BLUE "\n=== TEST: %s ===\n" COLOR_RESET, (name)); \
		trace_mark("TEST_START tid=%d %s\n", tid(), (name)); \
	} while (0)

#define TEST_PASS(msg) \
	do { \
		test_record_result(1, (msg)); \
	} while (0)

#define TEST_FAIL(msg) \
	do { \
		test_record_result(0, (msg)); \
	} while (0)

#define TEST_INFO(msg) \
	printf(COLOR_YELLOW "  ℹ INFO: %s\n" COLOR_RESET, (msg))

#define TEST_WARN(msg) \
	printf(COLOR_YELLOW "  ! WARN: %s\n" COLOR_RESET, (msg))

#define TEST_SKIP(msg) test_record_result(-1, (msg))

/* COUNT_RESULT - tally a plain ioctl result (no EAGAIN special-casing). */
#define COUNT_RESULT(ret, data) \
	do { \
		if ((ret) == 0) \
			(data)->success_count++; \
		else \
			(data)->fail_count++; \
	} while (0)

static uint32_t get_random_level(void)
{
	if (g_max_level <= g_min_level)
		return g_min_level;
	return g_min_level + (rand() % (g_max_level - g_min_level + 1));
}

/* per-thread PRNG state; rand_r() avoids global rand() data races */
static __thread unsigned int tls_rand_seed;

static void tls_seed_rand(int thread_id)
{
	tls_rand_seed = (unsigned int)time(NULL) ^ ((unsigned int)thread_id * 2654435761u);
}

/* rand_r wrapper used inside all thread functions. */
static int tls_rand(void)
{
	return (int)rand_r(&tls_rand_seed);
}

static uint32_t tls_random_level(void)
{
	if (g_max_level <= g_min_level)
		return g_min_level;
	return g_min_level + ((uint32_t)tls_rand() % (g_max_level - g_min_level + 1));
}

/* get_freq_for_level - kHz for a level index from the init-time table */
static uint32_t get_freq_for_level(uint32_t level)
{
	if (level >= g_num_levels || level >= MAX_PERF_LEVELS)
		return 0;
	return g_level_freqs[level];
}

/* set_level_with_retry - retry CPU_PERF_LEVEL_SET on EAGAIN (rate limiter) */
static int set_level_with_retry(int fd, uint32_t level)
{
	struct cpu_perf_level_req req;
	int ret;
	int retries = 0;

	req.level = level;
	do {
		ioctl_wait_gap();
		ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
		if (ret == 0 || errno != EAGAIN)
			break;
		usleep(5000);
		retries++;
	} while (retries < 400);

	/*
	 * On a successful SET, give firmware time to apply the transition
	 * before any follow-up GET so readback does not race the in-flight
	 * SCMI freq_set (see settle_after_set).
	 */
	if (ret == 0)
		settle_after_set();

	return ret;
}

/*
 * WAIT_FOR_LEVEL_TRAJ_MAX - bound on the poll-trajectory diagnostics buffer
 * in wait_for_level(). Kept at file scope (not inside the function) so the
 * macro definition does not leak into the function body, which confuses
 * static analyzers.
 */
#define WAIT_FOR_LEVEL_TRAJ_MAX 64

/* wait_for_level - poll CPU_PERF_LEVEL_GET with exponential backoff until expected or timeout */
static int wait_for_level(int fd, uint32_t expected_level,
			  uint64_t timeout_us, uint64_t *elapsed_us)
{
	struct cpu_perf_level_req req; /* ioctl writes before we read req.level */
	uint64_t start    = get_time_us();
	uint64_t sleep_us = 50;
	const uint64_t max_sleep_us = 5000;
	/*
	 * Poll-trajectory diagnostics. On failure we dump the sequence of
	 * (timestamp_us_since_start, observed_level, ioctl_errno) so the
	 * caller can see whether the firmware ever transitioned, oscillated,
	 * or stayed pinned. Bounded to WAIT_FOR_LEVEL_TRAJ_MAX entries to
	 * keep stack usage modest and avoid runaway logs on long timeouts.
	 */
	struct {
		uint64_t t_us;
		uint32_t level;
		int      err;   /* errno if ioctl failed, else 0 */
		int      ok;    /* 1 if ioctl returned 0 */
	} traj[WAIT_FOR_LEVEL_TRAJ_MAX];
	unsigned int traj_n = 0;

	*elapsed_us = 0;

	do {
		int rc = ioctl(fd, CPU_PERF_LEVEL_GET, &req);
		uint64_t now = get_time_us() - start;

		if (traj_n < WAIT_FOR_LEVEL_TRAJ_MAX) {
			traj[traj_n].t_us  = now;
			traj[traj_n].level = (rc == 0) ? req.level : 0;
			traj[traj_n].err   = (rc == 0) ? 0 : errno;
			traj[traj_n].ok    = (rc == 0);
			traj_n++;
		}

		if (rc == 0 && req.level == expected_level) {
			*elapsed_us = now;
			return 0;
		}

		*elapsed_us = now;
		if (*elapsed_us >= timeout_us)
			break;

		usleep((useconds_t)sleep_us);
		/* Double with cap — avoid overshoot (e.g. 3200*2=6400 > 5000). */
		sleep_us = (sleep_us * 2 < max_sleep_us) ? sleep_us * 2 : max_sleep_us;
	} while (1);

	/*
	 * Failed to converge. Dump a compressed trajectory: collapse runs of
	 * identical (level, ok, err) tuples into a single line showing the
	 * first timestamp, last timestamp, and sample count. This makes the
	 * common "stuck at X for entire window" case a single line, while
	 * still surfacing transitions/oscillation as multiple lines.
	 */
	if (traj_n > 0) {
		unsigned int i = 0;

		fprintf(stderr,
			"  [wait_for_level] expected=%u timeout=%llu us samples=%u — trajectory:\n",
			expected_level, (unsigned long long)timeout_us, traj_n);
		while (i < traj_n) {
			unsigned int j = i + 1;

			while (j < traj_n &&
			       traj[j].level == traj[i].level &&
			       traj[j].ok    == traj[i].ok    &&
			       traj[j].err   == traj[i].err)
				j++;

			if (traj[i].ok)
				fprintf(stderr,
					"    [%6llu..%6llu us] level=%u  (%u sample%s)\n",
					(unsigned long long)traj[i].t_us,
					(unsigned long long)traj[j - 1].t_us,
					traj[i].level,
					j - i, (j - i) == 1 ? "" : "s");
			else
				fprintf(stderr,
					"    [%6llu..%6llu us] ioctl err=%d (%s)  (%u sample%s)\n",
					(unsigned long long)traj[i].t_us,
					(unsigned long long)traj[j - 1].t_us,
					traj[i].err, strerror(traj[i].err),
					j - i, (j - i) == 1 ? "" : "s");
			i = j;
		}
	}
	return -1;
}

static void check_level_result(uint32_t expected, uint32_t actual,
				const char *pass_msg, const char *fail_msg)
{
	if (actual == expected) {
		TEST_PASS(pass_msg);
	} else if (!domain_cluster_online(g_domain_id)) {
		TEST_WARN("all CPUs in this domain's cluster are offline; "
			  "firmware left the perf level stuck");
		printf("  Expected: %u, Actual: %u\n", expected, actual);
	} else {
		TEST_FAIL(fail_msg);
		printf("  Expected: %u, Actual: %u\n", expected, actual);
	}
}

/*
 * check_level_result_min - like check_level_result(), but for sites where
 * an external SCMI client may legitimately hold the aggregate above our
 * own request. Our vote participates in the driver's max-of-all-clients
 * aggregation, so the only guarantee is actual >= min_expected; an actual
 * level above that is a live external vote, not a bug.
 */
static void check_level_result_min(uint32_t min_expected, uint32_t actual,
				    const char *pass_msg, const char *fail_msg)
{
	if (actual >= min_expected) {
		TEST_PASS(pass_msg);
	} else if (!domain_cluster_online(g_domain_id)) {
		TEST_WARN("all CPUs in this domain's cluster are offline; "
			  "firmware left the perf level stuck");
		printf("  Expected at least: %u, Actual: %u\n", min_expected, actual);
	} else {
		TEST_FAIL(fail_msg);
		printf("  Expected at least: %u, Actual: %u\n", min_expected, actual);
	}
}

static int wait_and_get_actual(int fd, uint32_t expected,
			        uint64_t timeout_us, uint64_t *elapsed_us,
			        uint32_t *actual_level)
{
	if (wait_for_level(fd, expected, timeout_us, elapsed_us) == 0) {
		*actual_level = expected;
		return 0;
	}

	*actual_level = 0;
	get_current_level(fd, actual_level);
	return -1;
}

/*
 * wait_for_level_min - like wait_for_level(), but succeeds as soon as the
 * firmware-reported level is >= min_level, not only on an exact match.
 *
 * Needed anywhere our own request is compared via adjusted_level(): a live
 * external SCMI client's vote can rise or fall between the one-time floor
 * snapshot (refresh_floor_level()) and this check, so pinning an exact
 * expected value is inherently racy. The only invariant our own SET can
 * guarantee is that the aggregate never drops below what we asked for.
 */
static int wait_for_level_min(int fd, uint32_t min_level,
			       uint64_t timeout_us, uint64_t *elapsed_us,
			       uint32_t *actual_level)
{
	struct cpu_perf_level_req req;
	uint64_t start    = get_time_us();
	uint64_t sleep_us = 50;
	const uint64_t max_sleep_us = 5000;

	*elapsed_us = 0;
	*actual_level = 0;

	do {
		int rc = ioctl(fd, CPU_PERF_LEVEL_GET, &req);
		uint64_t now = get_time_us() - start;

		if (rc == 0) {
			*actual_level = req.level;
			if (req.level >= min_level) {
				*elapsed_us = now;
				return 0;
			}
		}

		*elapsed_us = now;
		if (*elapsed_us >= timeout_us)
			break;

		usleep((useconds_t)sleep_us);
		/* Double with cap — avoid overshoot (e.g. 3200*2=6400 > 5000). */
		sleep_us = (sleep_us * 2 < max_sleep_us) ? sleep_us * 2 : max_sleep_us;
	} while (1);

	return -1;
}

static int check_level_async(int fd, uint32_t expected, uint64_t timeout_us,
			      const char *pass_msg, const char *fail_msg)
{
	uint64_t elapsed_us = 0;
	uint32_t stuck_level = 0;

	if (wait_and_get_actual(fd, expected, timeout_us, &elapsed_us, &stuck_level) == 0) {
		printf("  Level %u reached in %llu us\n",
		       expected, (unsigned long long)elapsed_us);
		TEST_PASS(pass_msg);
		return 1;
	} else if (!domain_cluster_online(g_domain_id)) {
		TEST_WARN("all CPUs in this domain's cluster are offline; "
			  "firmware left the perf level stuck");
		printf("  Expected: %u, Stuck at: %u after %llu us\n",
		       expected, stuck_level, (unsigned long long)elapsed_us);
		return 0;
	} else {
		TEST_FAIL(fail_msg);
		printf("  Expected: %u, Stuck at: %u after %llu us\n",
		       expected, stuck_level, (unsigned long long)elapsed_us);
		return -1;
	}
}

/* =========================================================================
 * Thread functions
 * ========================================================================= */

static int open_dev_for_thread(const thread_data_t *data)
{
	int fd = open(g_dev_path, O_RDWR);

	if (fd < 0)
		printf(COLOR_RED "  Thread %d: Failed to open device: %s\n"
		       COLOR_RESET, data->thread_id, strerror(errno));
	return fd;
}

static void thread_run(thread_data_t *data, const char *fn_name,
		       void (*iter_fn)(int fd, thread_data_t *data, int iter))
{
	int fd, i;

	trace_mark("THREAD_START tid=%d fn=%s id=%d\n", tid(), fn_name, data->thread_id);

	fd = open_dev_for_thread(data);
	if (fd < 0) {
		data->fail_count++;
		return;
	}

	for (i = 0; i < data->iterations; i++)
		iter_fn(fd, data, i);

	close(fd);
	trace_mark("THREAD_END tid=%d fn=%s id=%d ok=%d fail=%d\n",
		   tid(), fn_name, data->thread_id,
		   data->success_count, data->fail_count);
}

static int do_thermal_write(const char *base_path, unsigned int state,
			     const char *fn_name, int iter)
{
	int ret;

	trace_mark("THERMAL_SET tid=%d fn=%s iter=%d state=%u\n",
		   tid(), fn_name, iter, state);
	ret = write_thermal_attr(base_path, "cur_state", state);
	trace_mark("THERMAL_AFTER tid=%d fn=%s iter=%d ret=%d\n",
		   tid(), fn_name, iter, ret);
	return ret;
}

static int do_random_set(int fd, const char *fn_name, int id, int iter,
			  uint32_t *level_out)
{
	uint32_t new_level = tls_random_level();
	int ret;

	trace_mark("SET tid=%d fn=%s id=%d iter=%d idx=%u\n",
		   tid(), fn_name, id, iter, new_level);
	ret = set_level_with_retry(fd, new_level);
	trace_mark("IOCTL_AFTER tid=%d fn=%s id=%d iter=%d idx=%u ret=%d\n",
		   tid(), fn_name, id, iter, new_level, ret);
	if (level_out)
		*level_out = new_level;
	return ret;
}

static void *thread_rapid_changes(void *arg)
{
	thread_data_t *data = (thread_data_t *)arg;

	tls_seed_rand(data->thread_id);
	trace_mark("THREAD_START tid=%d fn=rapid_changes id=%d\n",
		   tid(), data->thread_id);
	run_random_set_loop("rapid_changes", data->thread_id, data);
	trace_mark("THREAD_END tid=%d fn=rapid_changes id=%d ok=%d fail=%d\n",
		   tid(), data->thread_id, data->success_count, data->fail_count);
	return NULL;
}

static void iter_continuous_reads(int fd, thread_data_t *data, int iter)
{
	struct cpu_perf_level_req req;
	int ret;

	memset(&req, 0, sizeof(req));
	trace_mark("IOCTL_BEFORE tid=%d fn=continuous_reads id=%d iter=%d cmd=CPU_PERF_LEVEL_GET\n",
		   tid(), data->thread_id, iter);
	ret = ioctl(fd, CPU_PERF_LEVEL_GET, &req);
	trace_mark("GET tid=%d fn=continuous_reads id=%d iter=%d idx=%u ret=%d\n",
		   tid(), data->thread_id, iter, req.level, ret);
	COUNT_RESULT(ret, data);
}

static void *thread_continuous_reads(void *arg)
{
	thread_run((thread_data_t *)arg, "continuous_reads", iter_continuous_reads);
	return NULL;
}

struct stress_thermal {
	char         base_path[512];
	unsigned int max_state;
	unsigned int original_state;
	unsigned int current;   /* current_thermal_state */
	int          active;    /* has_thermal */
};

/* Returns 0 for a usable snapshot, 1 if absent, -1 on a setup error. */
static int stress_thermal_init(int domain_id, struct stress_thermal *st)
{
	memset(st, 0, sizeof(*st));
	if (find_thermal_cooling_device(domain_id, st->base_path,
					sizeof(st->base_path)) < 0)
		return 1;
	if (read_thermal_uint(st->base_path, "max_state", &st->max_state) < 0 ||
	    read_thermal_uint(st->base_path, "cur_state", &st->original_state) < 0 ||
	    st->original_state > st->max_state) {
		TEST_FAIL("Cannot snapshot thermal state");
		return -1;
	}
	if (!st->max_state)
		return 1;
	st->active = 1;
	st->current = st->original_state;
	return 0;
}

static void mixed_ops_iter(int fd, thread_data_t *data, int iter,
			    struct stress_thermal *st, uint32_t *last_level)
{
	struct cpu_perf_levels_available avail;
	int op = tls_rand() % (st->active ? 4 : 3);
	int ret = -1;

	switch (op) {
	case 0: {
		uint32_t new_level = 0;

		ret = do_random_set(fd, "mixed_operations",
				    data->thread_id, iter, &new_level);
		if (ret == 0)
			*last_level = new_level;
		COUNT_RESULT(ret, data);
		break;
	}
	case 1: {
		uint32_t expected = *last_level;
		uint32_t actual = 0;
		uint64_t elapsed = 0;
		const uint64_t timeout_us = 500000;
		/*
		 * Other workers can change cur_state between any two syscalls.
		 * Verify the cap after joining them; a per-thread snapshot is
		 * not an oracle for the shared cooling device.
		 */
		if (st->active)
			ret = get_current_level(fd, &actual);
		else
			ret = wait_for_level_min(fd, expected, timeout_us,
						 &elapsed, &actual);
		if (ret == 0 && actual >= g_num_levels)
			ret = -1;
		COUNT_RESULT(ret, data);
		break;
	}
	case 2:
		ret = ioctl_get_available(fd, &avail);
		COUNT_RESULT(ret, data);
		break;
	case 3: {
		unsigned int new_state = (unsigned int)tls_rand() % (st->max_state + 1);

		ret = do_thermal_write(st->base_path, new_state,
				       "mixed_operations", iter);
		if (ret == 0)
			st->current = new_state;
		COUNT_RESULT(ret, data);
		break;
	}
	}
}

static void *thread_mixed_operations(void *arg)
{
	thread_data_t *data = (thread_data_t *)arg;
	struct stress_thermal st;
	uint32_t last_level = 0;
	int fd, i;

	tls_seed_rand(data->thread_id);
	trace_mark("THREAD_START tid=%d fn=mixed_operations id=%d\n",
		   tid(), data->thread_id);

	fd = open_dev_for_thread(data);
	if (fd < 0) {
		data->fail_count++;
		return NULL;
	}

	st = *data->thermal;
	if (set_level_with_retry(fd, 0) < 0) {
		data->fail_count++;
		close(fd);
		return NULL;
	}

	for (i = 0; i < data->iterations; i++)
		mixed_ops_iter(fd, data, i, &st, &last_level);

	/* The parent restores its snapshot after all workers have joined. */

	close(fd);
	trace_mark("THREAD_END tid=%d fn=mixed_operations id=%d ok=%d fail=%d\n",
		   tid(), data->thread_id, data->success_count, data->fail_count);
	return NULL;
}

/* =========================================================================
 * Individual test functions
 * ========================================================================= */

static int test_open_device(const char *dev_path)
{
	int fd;

	TEST_START("Open Device");

	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Failed to open device");
		printf("  Error: %s\n", strerror(errno));
		return -1;
	}

	TEST_PASS("Device opened successfully");
	return fd;
}

static int test_get_level(int fd)
{
	uint32_t level;

	TEST_START("Get Current Performance Level");

	if (get_current_level(fd, &level) < 0) {
		TEST_FAIL("CPU_PERF_LEVEL_GET failed");
		printf("  Error: %s\n", strerror(errno));
		return -1;
	}

	TEST_PASS("Got current performance level");
	printf("  Current Level Index: %u\n", level);
	return (int)level;
}

static int test_set_level(int fd, uint32_t level)
{
	int ret;

	TEST_START("Set Performance Level");

	trace_mark("IOCTL_BEFORE tid=%d fn=test_set_level cmd=CPU_PERF_LEVEL_SET level=%u\n",
		   tid(), level);
	ret = set_level_with_retry(fd, level);
	trace_mark("IOCTL_AFTER tid=%d fn=test_set_level cmd=CPU_PERF_LEVEL_SET level=%u ret=%d\n",
		   tid(), level, ret);
	if (ret < 0) {
		TEST_FAIL("CPU_PERF_LEVEL_SET failed");
		printf("  Error: %s (level=%u)\n", strerror(errno), level);
		return -1;
	}

	TEST_PASS("Set performance level successfully");
	printf("  Requested Level Index: %u\n", level);
	return 0;
}

static int test_get_available_levels(int fd)
{
	struct cpu_perf_levels_available avail;
	uint32_t i;
	int ret;

	TEST_START("Get Available Performance Levels");

	ret = ioctl_get_available(fd, &avail);
	if (ret < 0) {
		TEST_FAIL("CPU_PERF_LEVELS_GET_AVAILABLE failed");
		printf("  Error: %s\n", strerror(errno));
		return -1;
	}

	if (avail.num_levels == 0) {
		TEST_FAIL("Driver returned 0 available levels");
		return 0;
	}

	/* Verify indices are contiguous 0..N-1 */
	for (i = 0; i < avail.num_levels && i < MAX_PERF_LEVELS; i++) {
		if (avail.levels[i] != i) {
			TEST_FAIL("Level indices are not contiguous 0..N-1");
			printf("  levels[%u] = %u (expected %u)\n", i, avail.levels[i], i);
			return (int)avail.num_levels;
		}
	}

	TEST_PASS("Available levels are contiguous indices 0..N-1");
	printf("  Number of Levels: %u\n", avail.num_levels);

	for (i = 0; i < avail.num_levels && i < MAX_PERF_LEVELS; i++) {
		if (avail.freq_khz[i] == 0) {
			char _fail_msg[64];

			snprintf(_fail_msg, sizeof(_fail_msg),
				 "freq_khz[%u] is zero — driver did not populate frequencies", i);
			TEST_FAIL(_fail_msg);
			printf("  Level %u: index=%u freq=0 kHz\n", i, avail.levels[i]);
			return (int)avail.num_levels;
		}
		if (i > 0 && avail.freq_khz[i] <= avail.freq_khz[i - 1]) {
			TEST_FAIL("freq_khz[] is not monotonically increasing");
			printf("  Level %u: %u kHz <= Level %u: %u kHz\n",
			       i, avail.freq_khz[i], i - 1, avail.freq_khz[i - 1]);
			return (int)avail.num_levels;
		}
		printf("  Level %u: index=%u  freq=%u kHz\n",
		       i, avail.levels[i], avail.freq_khz[i]);
	}

	return (int)avail.num_levels;
}

/*
 * test_transition_latency_ioctl - verify the CPU_PERF_TRANSITION_LATENCY_GET
 * ioctl returns a sane, non-zero latency value.
 */
static void test_transition_latency_ioctl(int fd)
{
	struct cpu_perf_transition_latency lat;
	char path[512], buf[128];
	unsigned int sysfs_val;
	int ret;

	TEST_START("Transition Latency via CPU_PERF_TRANSITION_LATENCY_GET");

	memset(&lat, 0, sizeof(lat));
	trace_mark("IOCTL_BEFORE tid=%d fn=test_transition_latency cmd=CPU_PERF_TRANSITION_LATENCY_GET\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_TRANSITION_LATENCY_GET, &lat);
	trace_mark("IOCTL_AFTER tid=%d fn=test_transition_latency cmd=CPU_PERF_TRANSITION_LATENCY_GET ret=%d latency=%u\n",
		   tid(), ret, lat.latency_us);

	if (ret < 0) {
		TEST_FAIL("CPU_PERF_TRANSITION_LATENCY_GET ioctl failed");
		printf("  Error: %s (errno=%d)\n", strerror(errno), errno);
		return;
	}

	if (lat.latency_us == 0) {
		TEST_FAIL("Transition latency is 0 — driver or SCMI did not provide a value");
		return;
	}

	TEST_PASS("CPU_PERF_TRANSITION_LATENCY_GET returned non-zero latency");
	printf("  Transition latency: %u us\n", lat.latency_us);

	if (policy_attr_path(path, sizeof(path), "cpuinfo_transition_latency") < 0) {
		TEST_SKIP("Cannot resolve domain to a CPU policy for latency cross-check");
		return;
	}

	if (read_sysfs_attr(path, buf, sizeof(buf)) < 0 ||
	    parse_uint_strict(buf, &sysfs_val) < 0) {
		TEST_SKIP("cpuinfo_transition_latency sysfs not available — skipping cross-check");
		return;
	}

	printf("  cpuinfo_transition_latency (sysfs): %u\n", sysfs_val);

	if (sysfs_val == lat.latency_us) {
		TEST_PASS("Sysfs cpuinfo_transition_latency matches ioctl (both in us)");
	} else if (sysfs_val == (unsigned int)((uint64_t)lat.latency_us * 1000)) {
		TEST_PASS("Sysfs cpuinfo_transition_latency matches ioctl (sysfs in ns, ioctl in us)");
	} else {
		uint64_t latency_ns = (uint64_t)lat.latency_us * 1000;

		TEST_FAIL("Sysfs cpuinfo_transition_latency does not match ioctl value");
		printf("  ioctl: %u us, sysfs: %u (expected %u us or %" PRIu64 " ns)\n",
		       lat.latency_us, sysfs_val, lat.latency_us, latency_ns);
	}
}

static void test_invalid_ioctl(int fd)
{
	int ret;

	TEST_START("Invalid IOCTL Command");

	trace_mark("IOCTL_BEFORE tid=%d fn=test_invalid_ioctl cmd=0xDEADBEEF\n",
		   tid());
	ret = ioctl(fd, 0xDEADBEEF, NULL);
	trace_mark("IOCTL_AFTER tid=%d fn=test_invalid_ioctl cmd=0xDEADBEEF ret=%d errno=%d\n",
		   tid(), ret, errno);
	if (ret < 0 && errno == ENOTTY) {
		TEST_PASS("Invalid IOCTL correctly rejected with ENOTTY");
	} else {
		TEST_FAIL("Invalid IOCTL not properly rejected");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}
}

static void test_out_of_range_level(int fd, uint32_t num_levels)
{
	struct cpu_perf_level_req req;
	int ret;

	TEST_START("Out-of-Range Level Index");

	/* Request an index beyond num_levels */
	req.level = num_levels; /* valid range is [0, num_levels-1] */
	trace_mark("IOCTL_BEFORE tid=%d fn=test_out_of_range_level cmd=CPU_PERF_LEVEL_SET level=%u num_levels=%u\n",
		   tid(), req.level, num_levels);
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	trace_mark("IOCTL_AFTER tid=%d fn=test_out_of_range_level cmd=CPU_PERF_LEVEL_SET level=%u ret=%d errno=%d\n",
		   tid(), req.level, ret, errno);
	if (ret < 0 && errno == EINVAL) {
		TEST_PASS("Out-of-range index correctly rejected with EINVAL");
	} else {
		TEST_FAIL("Out-of-range index not properly rejected");
		printf("  ret=%d errno=%d (%s) for level=%u (max valid=%u)\n",
		       ret, errno, strerror(errno), req.level, num_levels - 1);
	}
}

/* =========================================================================
 * Sysfs tests
 * ========================================================================= */

static int read_sysfs_attr(const char *path, char *buf, size_t bufsz)
{
	FILE *fp = fopen(path, "r");

	if (!fp)
		return -1;

	if (!fgets(buf, (int)bufsz, fp)) {
		fclose(fp);
		return -1;
	}
	/* Strip trailing newline */
	buf[strcspn(buf, "\n")] = '\0';
	fclose(fp);
	return 0;
}

/* Device-tree cells are big-endian; reject truncated properties. */
static int read_dt_cells(const char *path, uint32_t *cells, size_t capacity)
{
	FILE *fp = fopen(path, "rb");
	size_t bytes;
	int extra, count;

	if (!fp)
		return -1;
	bytes = fread(cells, 1, capacity * sizeof(*cells), fp);
	extra = fgetc(fp);
	count = ferror(fp) || extra != EOF || bytes % sizeof(*cells) ?
		-1 : (int)(bytes / sizeof(*cells));
	fclose(fp);
	for (int i = 0; i < count; i++)
		cells[i] = ntohl(cells[i]);
	return count;
}

/* nftw callback context; topology discovery runs only in the main thread. */
static uint32_t dt_provider_phandle;
static int dt_provider_cells;

static int find_pd_provider(const char *path, const struct stat *st,
			    int type, struct FTW *walk)
{
	uint32_t value;
	char cells_path[PATH_MAX];
	int len;

	(void)st;
	if (type != FTW_F || strcmp(path + walk->base, "phandle") != 0 ||
	    read_dt_cells(path, &value, 1) != 1 || value != dt_provider_phandle)
		return 0;
	len = snprintf(cells_path, sizeof(cells_path), "%.*s#power-domain-cells",
		       walk->base, path);
	if (len > 0 && (size_t)len < sizeof(cells_path) &&
	    read_dt_cells(cells_path, &value, 1) == 1 && value <= 16)
		dt_provider_cells = (int)value;
	return 1;
}

static int cpu_perf_domain(const char *cpu_path)
{
	uint32_t cells[64];
	char path[PATH_MAX], names[256];
	FILE *fp;
	size_t bytes, offset = 0;
	int count, perf_index = 0, found = 0;

	snprintf(path, sizeof(path), "%s/of_node/clocks", cpu_path);
	count = read_dt_cells(path, cells, 64);
	if (count >= 2 && cells[1] <= INT_MAX)
		return (int)cells[1];

	snprintf(path, sizeof(path), "%s/of_node/power-domain-names", cpu_path);
	fp = fopen(path, "rb");
	if (!fp)
		return -1;
	bytes = fread(names, 1, sizeof(names), fp);
	fclose(fp);
	while (offset < bytes) {
		size_t len = strnlen(names + offset, bytes - offset);

		if (len == bytes - offset)
			return -1;
		if (strcmp(names + offset, "perf") == 0) {
			found = 1;
			break;
		}
		offset += len + 1;
		perf_index++;
	}
	if (!found)
		return -1;
	snprintf(path, sizeof(path), "%s/of_node/power-domains", cpu_path);
	count = read_dt_cells(path, cells, 64);
	offset = 0;
	for (int index = 0; offset < (size_t)(count > 0 ? count : 0); index++) {
		dt_provider_phandle = cells[offset++];
		dt_provider_cells = -1;
		nftw("/sys/firmware/devicetree/base", find_pd_provider, 16, FTW_PHYS);
		if (dt_provider_cells < 0 || offset + dt_provider_cells > (size_t)count)
			return -1;
		if (index == perf_index)
			return dt_provider_cells > 0 && cells[offset] <= INT_MAX ?
				(int)cells[offset] : -1;
		offset += dt_provider_cells;
	}
	return -1;
}

static int find_policy_cpu(int domain_id)
{
	glob_t cpus = {0};
	int first = -1;

	if (glob("/sys/devices/system/cpu/cpu[0-9]*", 0, NULL, &cpus) != 0) {
		globfree(&cpus);
		return -1;
	}
	for (size_t i = 0; i < cpus.gl_pathc; i++) {
		const char *name = strrchr(cpus.gl_pathv[i], '/');
		int cpu;

		if (!name || parse_int_strict(name + 4, &cpu) < 0 || cpu < 0)
			continue;
		if ((first < 0 || cpu < first) && cpu_perf_domain(cpus.gl_pathv[i]) == domain_id)
			first = cpu;
	}
	globfree(&cpus);
	return first;
}

/*
 * domain_cluster_online - is at least one CPU mapped to domain_id online?
 *
 * Firmware silently parks/ignores SCMI perf-level requests for a domain
 * whose cluster has no online CPU (it still ACKs the SET with ret=0, but
 * never applies it). Callers use this to tell that expected condition
 * apart from a genuine driver/firmware failure to reach a requested level.
 *
 * Returns 1 if any matching CPU is online (or domain->CPU mapping could
 * not be resolved, so the condition can't be confirmed), 0 only if at
 * least one CPU was mapped to domain_id and every one of them is offline.
 */
static int domain_cluster_online(int domain_id)
{
	glob_t cpus = {0};
	int matched = 0;
	int any_online = 0;

	if (glob("/sys/devices/system/cpu/cpu[0-9]*", 0, NULL, &cpus) != 0) {
		globfree(&cpus);
		return 1;
	}
	for (size_t i = 0; i < cpus.gl_pathc; i++) {
		const char *name = strrchr(cpus.gl_pathv[i], '/');
		char online_path[PATH_MAX];
		char val[8];
		int cpu;

		if (!name || parse_int_strict(name + 4, &cpu) < 0 || cpu < 0)
			continue;
		if (cpu_perf_domain(cpus.gl_pathv[i]) != domain_id)
			continue;
		matched = 1;
		snprintf(online_path, sizeof(online_path), "%s/online", cpus.gl_pathv[i]);
		/* Missing "online" file (e.g. cpu0 w/o hotplug) means always-online. */
		if (read_sysfs_attr(online_path, val, sizeof(val)) != 0 || atoi(val) != 0) {
			any_online = 1;
			break;
		}
	}
	globfree(&cpus);
	return matched ? any_online : 1;
}

/*
 * Compatibility for stale call sites in generated/build-tree copies.
 * Offline clusters must not skip whole tests anymore; verification helpers
 * decide whether a stuck level is a warning or a real failure after running.
 */
static int __attribute__((unused)) skip_if_domain_offline(void)
{
	return 0;
}

static int policy_attr_path(char *path, size_t size, const char *attr)
{
	int len;

	if (g_policy_cpu < 0)
		return -1;
	len = snprintf(path, size, "/sys/devices/system/cpu/cpufreq/policy%d/%s",
		       g_policy_cpu, attr);
	return len < 0 || (size_t)len >= size ? -1 : 0;
}

static void test_sysfs_readable(const char *path, const char *attr_name,
				 const char *unit)
{
	char buf[1024];
	char pass_msg[256];
	char fail_msg[256];

	snprintf(pass_msg, sizeof(pass_msg), "%s readable", attr_name);
	snprintf(fail_msg, sizeof(fail_msg), "%s not readable", attr_name);

	if (read_sysfs_attr(path, buf, sizeof(buf)) == 0) {
		TEST_PASS(pass_msg);
		if (unit)
			printf("  %s: %s %s\n", attr_name, buf, unit);
		else
			printf("  %s: %s\n", attr_name, buf);
	} else {
		TEST_FAIL(fail_msg);
	}
}

static void test_sysfs_policy_dir(int domain_id)
{
	static const char *attrs[] = {
		"scaling_cur_freq", "scaling_available_frequencies",
		"affected_cpus", "cpuinfo_transition_latency"
	};
	char path[512];
	struct stat st;

	TEST_START("Sysfs Policy Directory");
	if (policy_attr_path(path, sizeof(path), "") < 0 ||
	    stat(path, &st) < 0 || !S_ISDIR(st.st_mode)) {
		TEST_SKIP("Domain policy directory unavailable");
		return;
	}
	printf("  Domain %d maps to policy%d\n", domain_id, g_policy_cpu);
	for (size_t i = 0; i < sizeof(attrs) / sizeof(attrs[0]); i++) {
		if (policy_attr_path(path, sizeof(path), attrs[i]) == 0)
			test_sysfs_readable(path, attrs[i], NULL);
	}
}

/* write_sysfs_attr - write via write(2) to propagate kernel errors (e.g. -EAGAIN) faithfully */
static int write_sysfs_attr(const char *path, unsigned int value)
{
	char buf[32];
	int fd;
	ssize_t ret;
	int len, saved_errno;

	len = snprintf(buf, sizeof(buf), "%u\n", value);
	if (len < 0 || len >= (int)sizeof(buf))
		return -1;

	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;

	ret = write(fd, buf, (size_t)len);
	saved_errno = ret < 0 ? errno : EIO;
	close(fd);
	if (ret != (ssize_t)len)
		errno = saved_errno;
	return (ret == (ssize_t)len) ? 0 : -1;
}

static int write_thermal_attr(const char *base_path, const char *attr,
			       unsigned int value)
{
	char path[512];

	snprintf(path, sizeof(path), "%s/%s", base_path, attr);
	return write_sysfs_attr(path, value);
}

/* write_thermal_attr_with_retry - retry on EAGAIN from the SCMI rate limiter */
static int write_thermal_attr_with_retry(const char *base_path, const char *attr,
					  unsigned int value)
{
	int ret;
	int retries = 0;

	do {
		ret = write_thermal_attr(base_path, attr, value);
		if (ret == 0 || errno != EAGAIN)
			break;
		usleep(1000);
		retries++;
	} while (retries < 200);

	return ret;
}

static int get_current_level(int fd, uint32_t *level)
{
	struct cpu_perf_level_req req;
	int ret;

	memset(&req, 0, sizeof(req));
	trace_mark("IOCTL_BEFORE tid=%d fn=get_current_level cmd=CPU_PERF_LEVEL_GET\n",
		   tid());
	ioctl_wait_gap();
	ret = ioctl(fd, CPU_PERF_LEVEL_GET, &req);
	trace_mark("IOCTL_AFTER tid=%d fn=get_current_level cmd=CPU_PERF_LEVEL_GET level=%u ret=%d\n",
		   tid(), req.level, ret);
	if (ret < 0)
		return -1;

	*level = req.level;
	return 0;
}

static int set_client_level(int fd, uint32_t level, const char *tag)
{
	int ret;

	trace_mark("IOCTL_BEFORE tid=%d fn=%s cmd=CPU_PERF_LEVEL_SET level=%u\n",
		   tid(), tag, level);
	ret = set_level_with_retry(fd, level);
	trace_mark("IOCTL_AFTER tid=%d fn=%s cmd=CPU_PERF_LEVEL_SET level=%u ret=%d\n",
		   tid(), tag, level, ret);
	return ret;
}

static int ioctl_get_available(int fd, struct cpu_perf_levels_available *avail)
{
	int ret;

	memset(avail, 0, sizeof(*avail));
	trace_mark("IOCTL_BEFORE tid=%d fn=get_available cmd=CPU_PERF_LEVELS_GET_AVAILABLE\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_LEVELS_GET_AVAILABLE, avail);
	trace_mark("IOCTL_AFTER tid=%d fn=get_available cmd=CPU_PERF_LEVELS_GET_AVAILABLE num_levels=%u ret=%d\n",
		   tid(), avail->num_levels, ret);
	return ret;
}

static int parse_uint_strict(const char *buf, unsigned int *value)
{
	char *endp;
	unsigned long parsed;

	if (!buf || !value)
		return -1;

	errno = 0;
	parsed = strtoul(buf, &endp, 10);
	if (errno != 0 || endp == buf)
		return -1;

	while (*endp == ' ' || *endp == '\t' || *endp == '\n')
		endp++;

	if (*endp != '\0')
		return -1;

	if (parsed > UINT32_MAX)
		return -1;

	*value = (unsigned int)parsed;
	return 0;
}

static int read_thermal_uint(const char *base_path, const char *attr,
			      unsigned int *value)
{
	char path[512];
	char buf[128];

	snprintf(path, sizeof(path), "%s/%s", base_path, attr);
	if (read_sysfs_attr(path, buf, sizeof(buf)) < 0 ||
	    parse_uint_strict(buf, value) < 0)
		return -1;
	return 0;
}

static int restore_thermal_state(const char *base_path, unsigned int state)
{
	unsigned int actual;

	if (write_thermal_attr_with_retry(base_path, "cur_state", state) < 0 ||
	    read_thermal_uint(base_path, "cur_state", &actual) < 0 || actual != state) {
		TEST_FAIL("Failed to restore original thermal state");
		return -1;
	}
	return 0;
}

static int parse_int_strict(const char *buf, int *value)
{
	char *endp;
	long parsed;

	if (!buf || !value)
		return -1;

	errno = 0;
	parsed = strtol(buf, &endp, 10);
	if (errno != 0 || endp == buf)
		return -1;

	while (*endp == ' ' || *endp == '\t' || *endp == '\n')
		endp++;

	if (*endp != '\0')
		return -1;

	if (parsed < INT32_MIN || parsed > INT32_MAX)
		return -1;

	*value = (int)parsed;
	return 0;
}

/*
 * find_thermal_cooling_device - locate the cooling device for @domain_id.
 *
 * Pass 1 only accepts the domain-qualified type ("vm-thermal-cpufreqN"),
 * which unambiguously names this domain. The generic, domain-less type
 * strings ("vm-thermal-cpufreq", "thermal-cpufreq", "cpufreq") are only
 * accepted as a legacy fallback for domain 0, and only once pass 1 has
 * scanned every cooling device without finding a domain-qualified match —
 * otherwise, on a multi-domain system, they could match a cooling device
 * belonging to a different cpufreq cluster/domain entirely.
 */
static int find_thermal_cooling_device(int domain_id, char *base_path, size_t base_path_sz)
{
	char path[512];
	char type[128];
	char domain_type[128];
	int i;

	snprintf(domain_type, sizeof(domain_type), "vm-thermal-cpufreq%d", domain_id);

	for (i = 0; i < 256; i++) {
		snprintf(path, sizeof(path),
			 "/sys/class/thermal/cooling_device%d/type", i);

		if (read_sysfs_attr(path, type, sizeof(type)) < 0)
			continue;

		if (strcmp(type, domain_type) == 0) {
			snprintf(base_path, base_path_sz,
				 "/sys/class/thermal/cooling_device%d", i);
			return 0;
		}
	}

	if (domain_id != 0)
		return -1;

	for (i = 0; i < 256; i++) {
		snprintf(path, sizeof(path),
			 "/sys/class/thermal/cooling_device%d/type", i);

		if (read_sysfs_attr(path, type, sizeof(type)) < 0)
			continue;

		if (strcmp(type, "vm-thermal-cpufreq") == 0 ||
		    strcmp(type, "thermal-cpufreq") == 0 ||
		    strcmp(type, "cpufreq") == 0) {
			snprintf(base_path, base_path_sz,
				 "/sys/class/thermal/cooling_device%d", i);
			return 0;
		}
	}

	return -1;
}

/*
 * struct thermal_ctx - context for thermal throttle tests.
 *
 * Holds the cooling device base path, the original cur_state (for cleanup),
 * max_state, the cpufreq device fd, and a flag indicating whether cur_state
 * was modified and needs to be restored on cleanup.
 */
struct thermal_ctx {
	char base_path[512];
	unsigned int max_state;
	unsigned int original_state;
	int fd;
	int state_modified;
};
static void thermal_ctx_cleanup(struct thermal_ctx *ctx);

/*
 * thermal_ctx_init - locate the cooling device, read its state, open the
 * cpufreq device fd, and populate @ctx.
 *
 * Returns  0 on success (caller must call thermal_ctx_cleanup() when done).
 * Returns -1 if the test should be skipped or a hard failure occurred.
 */
static int thermal_ctx_init(const char *dev_path, int domain_id,
			     struct thermal_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->fd = -1;

	if (find_thermal_cooling_device(domain_id, ctx->base_path,
					sizeof(ctx->base_path)) < 0) {
		TEST_SKIP("Thermal cooling device not found (test skipped)");
		return -1;
	}

	if (read_thermal_uint(ctx->base_path, "max_state", &ctx->max_state) < 0) {
		TEST_FAIL("Unable to read thermal max_state");
		return -1;
	}

	if (ctx->max_state == 0) {
		TEST_SKIP("Cooling device reports max_state=0, test skipped");
		return -1;
	}

	if (read_thermal_uint(ctx->base_path, "cur_state",
			      &ctx->original_state) < 0) {
		TEST_FAIL("Unable to read thermal cur_state");
		return -1;
	}

	ctx->fd = open(dev_path, O_RDWR);
	if (ctx->fd < 0) {
		TEST_FAIL("Failed to open device");
		printf("  Error: %s\n", strerror(errno));
		return -1;
	}

	return 0;
}

/*
 * thermal_ctx_set_state - write @state to cur_state and mark as modified.
 *
 * Uses write_thermal_attr_with_retry() so that a transient -EAGAIN from the
 * driver's SCMI rate limiter does not cause a spurious test failure.
 *
 * Returns 0 on success, -1 if the write failed (cur_state not writable).
 */

static int rate_limit_test_ready(void)
{
	char buf[32];

	if (!g_exclusive) {
		TEST_SKIP("Rate-limit assertions require -x with other frequency and thermal writers stopped");
		return 0;
	}
	if (g_num_levels < 2 || !g_transition_latency_us) {
		TEST_SKIP("Rate-limit test needs two levels and a nonzero latency");
		return 0;
	}
	if (read_sysfs_attr("/sys/module/qcom_vm_cpufreq/parameters/rate_limit", buf, sizeof(buf)) < 0 ||
	    (strcmp(buf, "Y") != 0 && strcmp(buf, "1") != 0)) {
		TEST_SKIP("Load qcom_vm_cpufreq with rate_limit=1 to exercise rejection and rollback");
		return 0;
	}
	return 1;
}

static void thermal_write_error(const char *msg)
{
	int err = errno;

	if (err == EACCES || err == EPERM || err == EROFS)
		TEST_SKIP("Thermal cur_state is not writable");
	else {
		TEST_FAIL(msg);
		printf("  Thermal write error: %s\n", strerror(err));
	}
}

static int thermal_ctx_set_state(struct thermal_ctx *ctx, unsigned int state)
{
	/* The driver updates cur_state even when the subsequent SCMI call fails. */
	if (write_thermal_attr_with_retry(ctx->base_path, "cur_state", state) < 0)
		return -1;
	ctx->state_modified = 1;
	return 0;
}

/*
 * thermal_ctx_restore_state - write original_state back to cur_state and
 * clear the state_modified flag.  Returns 0 on success, -1 on failure.
 */
static int thermal_ctx_restore_state(struct thermal_ctx *ctx)
{
	if (!ctx->state_modified)
		return 0;
	if (restore_thermal_state(ctx->base_path, ctx->original_state) < 0)
		return -1;
	ctx->state_modified = 0;
	return 0;
}

/*
 * thermal_ctx_init_at_max - init thermal context and set the client fd to
 * g_max_level in one step.
 *
 * Eliminates the repeated 6-line init + set-max-level + goto-cleanup block
 * that opens every thermal edge-case test.  On any failure the context is
 * cleaned up internally; the caller only needs to handle the -1 return.
 */
static int thermal_ctx_init_at_max(const char *dev_path, int domain_id,
				    struct thermal_ctx *ctx, const char *tag)
{
	if (thermal_ctx_init(dev_path, domain_id, ctx) < 0)
		return -1;
	if (set_client_level(ctx->fd, g_max_level, tag) < 0) {
		TEST_FAIL("Failed to set client to max level");
		thermal_ctx_cleanup(ctx);
		return -1;
	}
	return 0;
}

/*
 * thermal_ctx_cleanup - close the device fd and restore cur_state if it was
 * modified during the test.
 */
static void thermal_ctx_cleanup(struct thermal_ctx *ctx)
{
	if (ctx->fd >= 0) {
		close(ctx->fd);
		ctx->fd = -1;
	}
	thermal_ctx_restore_state(ctx);
}

static void test_thermal_cooling_device_sysfs(int domain_id)
{
	char base_path[512];
	char path[640];

	TEST_START("Thermal Cooling Device Sysfs");

	if (find_thermal_cooling_device(domain_id, base_path,
					sizeof(base_path)) < 0) {
		TEST_SKIP("Thermal cooling device not found (thermal sysfs optional)");
		printf("  Expected type: vm-thermal-cpufreq%d\n", domain_id);
		return;
	}

	TEST_PASS("Thermal cooling device found");
	printf("  Path: %s\n", base_path);

	snprintf(path, sizeof(path), "%s/type", base_path);
	test_sysfs_readable(path, "cooling device type", NULL);

	snprintf(path, sizeof(path), "%s/cur_state", base_path);
	test_sysfs_readable(path, "cur_state", NULL);

	snprintf(path, sizeof(path), "%s/max_state", base_path);
	test_sysfs_readable(path, "max_state", NULL);
}

/*
 * get_level_and_check - read current level and compare against @expected.
 *
 * Returns 0 and emits TEST_PASS/TEST_FAIL via check_level_result on success.
 * Returns -1 and emits TEST_FAIL if get_current_level itself fails.
 */
static int get_level_and_check(int fd, uint32_t expected,
				const char *pass_msg, const char *fail_msg)
{
	uint32_t actual;

	if (get_current_level(fd, &actual) < 0) {
		TEST_FAIL("Failed to read current level");
		return -1;
	}
	check_level_result(expected, actual, pass_msg, fail_msg);
	return 0;
}

/*
 * thermal_read_and_verify_cap - poll until the current level equals g_min_level
 * or a 500 ms timeout expires.
 *
 * The thermal cap triggers a synchronous SCMI freq_set, but perf_ops->freq_get
 * can return a stale value immediately after the write if the firmware hasn't
 * reflected the change yet.  Polling with check_level_async() gives the
 * firmware time to settle, matching the SET→verify pattern used elsewhere.
 *
 * Returns 1 on pass, 0 on skip, -1 on fail.
 */
static int thermal_read_and_verify_cap(struct thermal_ctx *ctx,
				        const char *pass_msg,
				        const char *fail_msg)
{
	return check_level_async(ctx->fd, g_min_level, 500000, pass_msg, fail_msg);
}

/*
 * thermal_apply_and_verify_cap - write max_state to cur_state and verify
 * the level is capped to g_min_level.
 *
 * Combines thermal_ctx_set_state() + thermal_read_and_verify_cap() into a
 * single call for the common case where the fd remains open throughout.
 * test_thermal_no_active_client() cannot use this directly because it must
 * close and reopen the fd between the two steps; it calls each helper
 * separately instead.
 *
 * Returns  1 if the requested cap is observed.
 * Returns  0 if the cap is not observed but the domain cluster is offline
 *            and the stuck level was reported as a warning.
 * Returns -1 if cur_state is not writable (thermal_write_error() records SKIP)
 *            or if level verification fails on an online cluster.
 */
static int thermal_apply_and_verify_cap(struct thermal_ctx *ctx,
					  const char *skip_msg,
					  const char *pass_msg,
					  const char *fail_msg)
{
	if (thermal_ctx_set_state(ctx, ctx->max_state) < 0) {
		thermal_write_error(skip_msg);
		return -1;
	}

	return thermal_read_and_verify_cap(ctx, pass_msg, fail_msg);
}

static void test_thermal_no_active_client(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	uint32_t before_level = 0;

	TEST_START("Thermal Throttle Without Active Client");


	if (thermal_ctx_init(dev_path, domain_id, &ctx) < 0)
		return;

	if (get_current_level(ctx.fd, &before_level) < 0) {
		TEST_FAIL("Failed to read level before no-client thermal test");
		goto cleanup;
	}

	/* Close fd to simulate "no active client" before throttling */
	close(ctx.fd);
	ctx.fd = -1;

	/*
	 * thermal_apply_and_verify_cap() cannot be used here because the fd
	 * must be closed before the thermal write and reopened after.
	 * Call the two halves separately.
	 */
	if (thermal_ctx_set_state(&ctx, ctx.max_state) < 0) {
		thermal_write_error("Thermal state write failed");
		goto cleanup;
	}

	ctx.fd = open(dev_path, O_RDWR);
	if (ctx.fd < 0) {
		TEST_FAIL("Failed to reopen device");
		goto cleanup;
	}

	printf("  Level before throttle: %u, expected after throttle: %u\n",
	       before_level, g_min_level);
	thermal_read_and_verify_cap(&ctx,
		"Thermal throttle without active clients correctly caps to expected level",
		"Thermal throttle without active clients failed to cap to expected level");

cleanup:
	thermal_ctx_cleanup(&ctx);
}

static void test_thermal_with_active_client(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	uint32_t max_level;

	TEST_START("Thermal Throttle With Active Client");


	if (thermal_ctx_init(dev_path, domain_id, &ctx) < 0)
		return;

	max_level = g_max_level;
	if (set_client_level(ctx.fd, max_level, "test_thermal_active_pre") < 0) {
		TEST_FAIL("Failed to set active client to max level");
		goto cleanup;
	}

	/* Measure actual hardware baseline before applying any cap. */
	{
		uint32_t baseline = 0;
		uint64_t elapsed = 0;

		if (wait_and_get_actual(ctx.fd, max_level, 500000,
					&elapsed, &baseline) != 0 &&
		    baseline == 0) {
			TEST_FAIL("Failed to read baseline level before thermal cap");
			goto cleanup;
		}
		if (baseline != max_level)
			printf("  Note: hardware baseline is level %u (below requested %u)\n",
			       baseline, max_level);
		max_level = baseline;
	}

	printf("  Requested level: %u, expected throttled level: %u\n",
	       max_level, g_min_level);
	if (thermal_apply_and_verify_cap(&ctx,
			"cur_state is not writable from userspace; skipping active throttle validation",
			"Thermal throttle strictly caps active client request",
			"Thermal throttle did not cap active client request to expected level") < 0)
		goto cleanup;

	/* Restore within the test flow to verify restoration behavior */
	if (thermal_ctx_restore_state(&ctx) == 0) {
		if (set_client_level(ctx.fd, max_level, "test_thermal_active_restore") < 0) {
			TEST_FAIL("Failed to restore active client after thermal throttle");
			goto cleanup;
		}

		printf("  Expected restored level: %u\n", max_level);
		check_level_async(ctx.fd, max_level, 500000,
				  "Clearing thermal throttle accurately restores active client request",
				  "Clearing thermal throttle did not restore active client request to expected level");
	} else {
		TEST_FAIL("Failed to restore thermal state to verify active client behavior");
	}

cleanup:
	thermal_ctx_cleanup(&ctx);
}

/* =========================================================================
 * Multi-client aggregation test
 * ========================================================================= */

static int open_clients(const char *dev_path, int *fds, int num_clients,
		        const char *error_msg)
{
	int i;

	for (i = 0; i < num_clients; i++) {
		fds[i] = open(dev_path, O_RDWR);
		if (fds[i] < 0) {
			printf(COLOR_RED "  %s (client %d): %s\n" COLOR_RESET,
			       error_msg, i, strerror(errno));
			while (--i >= 0)
				close(fds[i]);
			return -1;
		}
	}
	return 0;
}

static void test_multiple_clients(const char *dev_path, uint32_t num_levels)
{
	int fds[2];
	uint32_t level1, level2;

	TEST_START("Multiple Clients — SET-Driven Drop After Highest Vote Released");


	if (num_levels < 2) {
		TEST_INFO("Need at least 2 levels for multi-client test");
		return;
	}

	if (open_clients(dev_path, fds, 2, "Failed to open clients") < 0)
		return;

	/*
	 * Client 1 holds a lower vote; client 2 holds a higher vote so it
	 * becomes the aggregate maximum.  The driver uses sticky-last-value
	 * semantics (userspace-governor model): closing a client does NOT
	 * push a new level to firmware.  To release a high vote, the client
	 * must explicitly SET to a lower level before closing.  The test
	 * verifies that the SET (not the close) drives the drop.
	 */
	level1 = (num_levels > 3) ? (num_levels / 3)     : 1;
	level2 = (num_levels > 3) ? (2 * num_levels / 3) : (num_levels - 1);

	trace_mark("SET tid=%d fn=multiple_clients client=1 level=%u\n", tid(), level1);
	if (set_level_with_retry(fds[0], level1) < 0) {
		TEST_FAIL("Failed to set client 1 level");
		close(fds[1]);
		close(fds[0]);
		return;
	}

	trace_mark("SET tid=%d fn=multiple_clients client=2 level=%u\n", tid(), level2);
	if (set_level_with_retry(fds[1], level2) < 0) {
		TEST_FAIL("Failed to set client 2 level");
		close(fds[1]);
		close(fds[0]);
		return;
	}

	printf("  Client 1 level: %u  Client 2 level (highest vote): %u\n",
	       level1, level2);

	/*
	 * Client 2 explicitly drops its vote to level1 before closing.
	 * This SET drives the recompute; the subsequent close is a no-op
	 * for the aggregate (sticky semantics).
	 */
	trace_mark("SET tid=%d fn=multiple_clients client=2 SET_TO_LOWER level=%u\n",
		   tid(), level1);
	if (set_level_with_retry(fds[1], level1) < 0) {
		TEST_FAIL("Failed to lower client 2 vote before close");
		close(fds[1]);
		close(fds[0]);
		return;
	}

	trace_mark("WAIT_FOR_LEVEL tid=%d fn=multiple_clients after_SET expected=%u\n",
		   tid(), level1);
	check_level_async(fds[0], adjusted_level(level1), 500000,
			  "Aggregate drops to remaining vote after highest-vote SET-to-lower",
			  "Aggregate failed to drop after highest-vote client SET to lower");

	trace_mark("CLOSE tid=%d fn=multiple_clients client=2\n", tid());
	close(fds[1]);
	close(fds[0]);
}

/* =========================================================================
 * Concurrent tests
 * ========================================================================= */

static void init_thread_data(thread_data_t *data, int num_threads)
{
	int i;

	for (i = 0; i < num_threads; i++) {
		data[i].thread_id = i;
		data[i].iterations = g_iterations;
		data[i].success_count = 0;
		data[i].fail_count = 0;
		data[i].thermal = NULL;
	}
}

static int spawn_threads(pthread_t *threads, thread_data_t *data,
			  void *(*fn)(void *), int num_threads)
{
	int i;

	for (i = 0; i < num_threads; i++) {
		if (pthread_create(&threads[i], NULL, fn, &data[i]) != 0) {
			TEST_FAIL("Failed to create thread");
			/* Join already-started threads to prevent leaking them. */
			while (--i >= 0)
				pthread_join(threads[i], NULL);
			return -1;
		}
	}
	return 0;
}

static void join_threads_and_tally(pthread_t *threads, thread_data_t *data,
				    int num_threads,
				    int *total_success, int *total_fail)
{
	int i;

	*total_success = 0;
	*total_fail = 0;
	for (i = 0; i < num_threads; i++) {
		pthread_join(threads[i], NULL);
		*total_success += data[i].success_count;
		*total_fail += data[i].fail_count;
		printf("  Thread %d: %d ok, %d failed\n",
		       i, data[i].success_count, data[i].fail_count);
	}
}

/* With workers stopped, a max vote must converge to the current cap. */
static void verify_stress_thermal(const struct stress_thermal *st)
{
	unsigned int state;
	uint32_t expected;
	int fd;

	if (!st->active)
		return;
	if (read_thermal_uint(st->base_path, "cur_state", &state) < 0 ||
	    state > st->max_state) {
		TEST_FAIL("Cannot read thermal state after stress");
		return;
	}
	expected = st->max_state - state;
	if (expected > g_max_level)
		expected = g_max_level;
	fd = open(g_dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Cannot open device to verify thermal state after stress");
		return;
	}
	if (set_level_with_retry(fd, g_max_level) < 0)
		TEST_FAIL("Cannot establish max vote after thermal stress");
	else
		check_level_async(fd, expected, 500000,
				  "Aggregate respects thermal cap after workers stop",
				  "Aggregate does not match thermal cap after workers stop");
	close(fd);
}

static void run_thread_test(const char *name, void *(*fn)(void *),
			    int num_threads)
{
	pthread_t threads[MAX_THREADS];
	thread_data_t data[MAX_THREADS];
	struct stress_thermal thermal = {0};
	int total_success, total_fail;

	TEST_START(name);
	printf("  Threads: %d, iterations each: %d\n", num_threads, g_iterations);
	init_thread_data(data, num_threads);
	if (fn == thread_mixed_operations) {
		if (stress_thermal_init(g_domain_id, &thermal) < 0)
			return;
		for (int i = 0; i < num_threads; i++)
			data[i].thermal = &thermal;
	}
	trace_mark("THREAD_TEST_START tid=%d fn=%s threads=%d iters=%d\n",
		   tid(), name, num_threads, g_iterations);

	if (spawn_threads(threads, data, fn, num_threads) != 0)
		goto restore;

	join_threads_and_tally(threads, data, num_threads,
			       &total_success, &total_fail);
	printf("  Total: %d ok, %d failed\n", total_success, total_fail);
	trace_mark("THREAD_TEST_END tid=%d fn=%s ok=%d fail=%d\n",
		   tid(), name, total_success, total_fail);

	if (total_fail == 0 && total_success == num_threads * g_iterations)
		TEST_PASS("Concurrent test passed");
	else
		TEST_FAIL("Concurrent test had failed or missing operations");
	verify_stress_thermal(&thermal);
restore:
	if (thermal.active)
		restore_thermal_state(thermal.base_path, thermal.original_state);
}

/* =========================================================================
 * Multi-process test
 * ========================================================================= */

/*
 * run_random_set_loop - open g_dev_path, run g_iterations random SET
 * operations tagged with @fn_name/@worker_id, close the device.
 *
 * thread_rapid_changes passes its thread_data_t so COUNT_RESULT can tally
 * per-iteration results for run_thread_test().
 *
 * Returns 0 only if the device opened and every retried SET succeeded.
 */
static int run_random_set_loop(const char *fn_name, int worker_id,
			        thread_data_t *data)
{
	int fd, j, failed = 0;

	fd = open(g_dev_path, O_RDWR);
	if (fd < 0) {
		if (data) {
			data->fail_count++;
			printf(COLOR_RED "  Thread %d: Failed to open device: %s\n"
			       COLOR_RESET, worker_id, strerror(errno));
		}
		return -1;
	}

	for (j = 0; j < g_iterations; j++) {
		int ret = do_random_set(fd, fn_name, worker_id, j, NULL);

		if (data)
			COUNT_RESULT(ret, data);
		if (ret < 0)
			failed++;
	}

	close(fd);
	return failed ? -1 : 0;
}

/* =========================================================================
 * Stress test
 * ========================================================================= */

/*
 * stress_multi_client_iter - one iteration of the multi-client aggregation loop.
 *
 * Picks a random client and level, updates the shadow vote table, computes
 * the expected aggregate maximum, and polls until the hardware matches.
 * Extracted so test_stress_multi_client_aggregation() fits on one screen.
 */
static void stress_multi_client_iter(int *fds, uint32_t *client_votes,
				      int max_clients, int iter,
				      int *success, int *warned, int *failed)
{
	int target = rand() % max_clients;
	uint32_t level = get_random_level();
	uint32_t expected_max = 0;
	uint64_t elapsed = 0;
	uint32_t actual = 0;
	const uint64_t timeout_us = 500000; /* 500 ms */
	int j;

	if (set_level_with_retry(fds[target], level) != 0) {
		(*failed)++;
		return;
	}
	client_votes[target] = level;

	for (j = 0; j < max_clients; j++) {
		if (client_votes[j] > expected_max)
			expected_max = client_votes[j];
	}
	expected_max = adjusted_level(expected_max);

	if (wait_and_get_actual(fds[0], expected_max, timeout_us,
				&elapsed, &actual) == 0) {
		(*success)++;
	} else if (!domain_cluster_online(g_domain_id)) {
		printf(COLOR_YELLOW "  [Iter %d] WARN: Expected Max: %u, Actual: %u "
		       "(Changed client %d to %u, timed out after %llu us; "
		       "domain cluster offline)\n" COLOR_RESET,
		       iter, expected_max, actual, target, level,
		       (unsigned long long)elapsed);
		(*warned)++;
	} else {
		printf(COLOR_RED "  [Iter %d] Mismatch! Expected Max: %u, Actual: %u "
		       "(Changed client %d to %u, timed out after %llu us)\n" COLOR_RESET,
		       iter, expected_max, actual, target, level,
		       (unsigned long long)elapsed);
		(*failed)++;
	}
}

static void test_stress_multi_client_aggregation(const char *dev_path, uint32_t num_levels)
{
#define MAX_CLIENTS 10
	int fds[MAX_CLIENTS];
	uint32_t client_votes[MAX_CLIENTS] = {0};
	int i, success = 0, warned = 0, failed = 0;
	char title[64];

	snprintf(title, sizeof(title),
		 "Stress — Multi-Client Aggregation (%d iterations)", g_iterations);
	TEST_START(title);


	if (num_levels < 2) {
		TEST_INFO("Need at least 2 levels for multi-client stress test");
		return;
	}

	if (open_clients(dev_path, fds, MAX_CLIENTS,
			 "Failed to open clients for stress test") < 0)
		return;
	for (i = 0; i < MAX_CLIENTS; i++)
		set_level_with_retry(fds[i], 0);

	for (i = 0; i < g_iterations; i++)
		stress_multi_client_iter(fds, client_votes, MAX_CLIENTS, i,
					 &success, &warned, &failed);

	printf("  Successful Exact Matches: %d, Offline Warnings: %d, Failed Mismatches: %d\n",
	       success, warned, failed);

	for (i = 0; i < MAX_CLIENTS; i++)
		close(fds[i]);

	if (failed)
		TEST_FAIL("Driver aggregation math failed during stress test");
	else if (warned)
		TEST_PASS("Multi-client aggregation stress completed with offline warnings");
	else
		TEST_PASS("Multi-client aggregation mathematically perfect under stress");
#undef MAX_CLIENTS
}

/*
 * stress_random_mixed_iter - one iteration of the random-mixed stress loop.
 *
 * Handles SET / verify-with-thermal-cap / GET_AVAILABLE / thermal-write.
 * Mirrors mixed_ops_iter() but uses plain success/fail return values instead
 * of thread_data_t counters.  Extracted so test_stress_random_mixed() fits
 * on one screen.
 *
 * Returns 1 on success, 0 when validation warned but is non-fatal, -1 on failure.
 */
static int stress_random_mixed_iter(int fd, int iter,
				     struct stress_thermal *st,
				     uint32_t *last_level)
{
	struct cpu_perf_levels_available avail;
	int op = rand() % (st->active ? 4 : 3);
	int ret = -1;

	switch (op) {
	case 0: {
		uint32_t new_level = 0;

		ret = do_random_set(fd, "stress", 0, iter, &new_level);
		if (ret == 0) {
			*last_level = new_level;
			ret = 1;
		}
		break;
	}
	case 1: {
		uint32_t expected = adjusted_level(*last_level);
		uint32_t actual = 0;
		uint64_t elapsed = 0;
		const uint64_t timeout_us = 500000; /* 500 ms */

		if (st->active) {
			uint32_t cap = st->max_state - st->current;

			if (expected > cap)
				expected = cap;
		} else {
			/* No thermal cap — floor from external clients applies */
			expected = adjusted_level(expected);
		}
		trace_mark("WAIT_FOR_LEVEL tid=%d fn=stress iter=%d expected=%u\n",
			   tid(), iter, expected);
		if (wait_and_get_actual(fd, expected, timeout_us,
					&elapsed, &actual) == 0) {
			ret = 1;
		} else if (!domain_cluster_online(g_domain_id)) {
			printf(COLOR_YELLOW "  [Iter %d] WARN: Expected: %u, Actual: %u "
			       "(req=%u, therm_state=%u/%u, timed out after %llu us; "
			       "domain cluster offline)\n" COLOR_RESET,
			       iter, expected, actual,
			       *last_level, st->current, st->max_state,
			       (unsigned long long)elapsed);
			ret = 0;
		} else {
			printf(COLOR_RED "  [Iter %d] Mismatch! Expected: %u, Actual: %u "
			       "(req=%u, therm_state=%u/%u, timed out after %llu us)\n"
			       COLOR_RESET, iter, expected, actual,
			       *last_level, st->current, st->max_state,
			       (unsigned long long)elapsed);
			ret = -1;
		}
		trace_mark("IOCTL_AFTER tid=%d fn=stress_get iter=%d ret=%d\n",
			   tid(), iter, ret);
		break;
	}
	case 2:
		ret = ioctl_get_available(fd, &avail);
		if (ret == 0)
			ret = 1;
		break;
	case 3: {
		unsigned int new_state = rand() % (st->max_state + 1);

		ret = do_thermal_write(st->base_path, new_state, "stress", iter);
		if (ret == 0) {
			st->current = new_state;
			ret = 1;
		}
		break;
	}
	}
	return ret;
}

static void test_stress_random_mixed(int fd, int domain_id)
{
	struct stress_thermal st;
	uint32_t last_level = 0;
	int i, success = 0, warned = 0, failed = 0;
	char title[64];
	int ret;

	snprintf(title, sizeof(title),
		 "Stress — Random Mixed Operations (%d iterations)", g_iterations);
	TEST_START(title);


	if (stress_thermal_init(domain_id, &st) < 0)
		return;
	if (st.active)
		TEST_INFO("Thermal throttling will be randomly injected into stress test");

	if (set_level_with_retry(fd, 0) < 0) {
		TEST_FAIL("Failed to initialize stress client vote");
		return;
	}

	for (i = 0; i < g_iterations; i++) {
		ret = stress_random_mixed_iter(fd, i, &st, &last_level);
		if (ret > 0)
			success++;
		else if (ret == 0)
			warned++;
		else
			failed++;
	}

	if (st.active)
		restore_thermal_state(st.base_path, st.original_state);

	printf("  Successful: %d, Offline Warnings: %d, Failed: %d\n",
	       success, warned, failed);

	if (failed)
		TEST_FAIL("Failures detected during stress state validation");
	else if (warned)
		TEST_PASS("Stress test completed with offline warnings");
	else
		TEST_PASS("Stress test completed with perfect state validation");
}

/* =========================================================================
 * Thermal edge case tests
 * ========================================================================= */

static void test_thermal_edge_case_no_throttle(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;

	TEST_START("Thermal Edge Case — No Throttle (state=0)");


	/*
	 * Establish a known level before the test so the post-state=0
	 * comparison is deterministic.  Without this, level_before depends
	 * on whatever agg_applied_level previous tests left behind, making
	 * the equality check fragile.
	 */
	if (thermal_ctx_init_at_max(dev_path, domain_id, &ctx, "thermal_no_throttle_pre") < 0)
		return;

	if (thermal_ctx_set_state(&ctx, 0) < 0) {
		thermal_write_error("Thermal state write failed");
		goto cleanup;
	}

	get_level_and_check(ctx.fd, g_max_level,
			    "No throttle (state=0) preserves requested level",
			    "No throttle (state=0) unexpectedly changed level");

cleanup:
	thermal_ctx_cleanup(&ctx);
}

static void test_thermal_intermediate_states(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	uint32_t level_at_state[4];
	unsigned int test_states[4];
	int i, num_states;

	TEST_START("Thermal Edge Case — Intermediate States");


	if (thermal_ctx_init_at_max(dev_path, domain_id, &ctx, "thermal_intermediate_pre") < 0)
		return;

	num_states = (ctx.max_state >= 3) ? 4 : (ctx.max_state + 1);
	for (i = 0; i < num_states; i++)
		test_states[i] = (i * ctx.max_state) / (num_states - 1);

	for (i = 0; i < num_states; i++) {
		if (thermal_ctx_set_state(&ctx, test_states[i]) < 0) {
			thermal_write_error("Thermal state write failed");
			goto cleanup;
		}

		if (get_current_level(ctx.fd, &level_at_state[i]) < 0) {
			TEST_FAIL("Failed to read level at intermediate state");
			goto cleanup;
		}
	}

	int monotonic = 1;
	for (i = 1; i < num_states; i++) {
		if (level_at_state[i] > level_at_state[i-1]) {
			monotonic = 0;
			break;
		}
	}

	if (monotonic) {
		TEST_PASS("Thermal states monotonically decrease frequency");
		for (i = 0; i < num_states; i++)
			printf("  state=%u: level=%u\n", test_states[i], level_at_state[i]);
	} else {
		TEST_FAIL("Thermal states do not monotonically decrease frequency");
		for (i = 0; i < num_states; i++)
			printf("  state=%u: level=%u\n", test_states[i], level_at_state[i]);
	}

cleanup:
	thermal_ctx_cleanup(&ctx);
}

/* =========================================================================
 * Concurrent thermal + client operations stress test
 * ========================================================================= */

struct thermal_client_stress_ctx {
	const char *dev_path;
	int domain_id;
	int iterations;
	int success_count;
	int fail_count;
	const struct stress_thermal *thermal;
};

/*
 * thermal_stress_iter - one iteration of the concurrent thermal+client loop.
 *
 * Picks a random freq level and a random thermal state, applies both, then
 * reads the current level.  Results are tallied into @ctx counters.
 */
static void thermal_stress_iter(int fd, const struct stress_thermal *st,
				 struct thermal_client_stress_ctx *ctx)
{
	uint32_t new_level     = tls_random_level();
	unsigned int new_state = (unsigned int)tls_rand() % (st->max_state + 1);
	uint32_t level;
	int ret;

	ret = set_level_with_retry(fd, new_level);
	if (ret == 0)
		ctx->success_count++;
	else
		ctx->fail_count++;

	ret = write_thermal_attr_with_retry(st->base_path, "cur_state", new_state);
	if (ret == 0)
		ctx->success_count++;
	else
		ctx->fail_count++;

	if (get_current_level(fd, &level) == 0 && level < g_num_levels)
		ctx->success_count++;
	else
		ctx->fail_count++;
}

static void *thread_thermal_client_stress(void *arg)
{
	struct thermal_client_stress_ctx *ctx = (struct thermal_client_stress_ctx *)arg;
	int fd, i;

	tls_seed_rand((int)(uintptr_t)arg); /* unique seed per thread */
	trace_mark("THREAD_START tid=%d fn=thermal_client_stress\n", tid());

	fd = open(ctx->dev_path, O_RDWR);
	if (fd < 0) {
		ctx->fail_count++;
		printf(COLOR_RED "  Failed to open device: %s\n" COLOR_RESET,
		       strerror(errno));
		return NULL;
	}

	for (i = 0; i < ctx->iterations; i++)
		thermal_stress_iter(fd, ctx->thermal, ctx);

	close(fd);
	trace_mark("THREAD_END tid=%d fn=thermal_client_stress ok=%d fail=%d\n",
		   tid(), ctx->success_count, ctx->fail_count);
	return NULL;
}

/*
 * spawn_and_join_thermal_stress - create @n threads running
 * thread_thermal_client_stress, join them all, and tally results.
 *
 * Returns 0 if all threads succeeded, -1 if any pthread_create failed.
 * On partial pthread_create failure, already-started threads are joined
 * before returning so no threads are leaked.
 */
static int spawn_and_join_thermal_stress(pthread_t *threads,
					  struct thermal_client_stress_ctx *ctx,
					  int n,
					  int *total_success, int *total_fail)
{
	int i;

	*total_success = 0;
	*total_fail    = 0;

	for (i = 0; i < n; i++) {
		if (pthread_create(&threads[i], NULL,
				   thread_thermal_client_stress, &ctx[i]) != 0) {
			TEST_FAIL("Failed to create thread");
			while (--i >= 0)
				pthread_join(threads[i], NULL);
			return -1;
		}
	}

	for (i = 0; i < n; i++) {
		pthread_join(threads[i], NULL);
		*total_success += ctx[i].success_count;
		*total_fail    += ctx[i].fail_count;
		printf("  Thread %d: %d ok, %d failed\n",
		       i, ctx[i].success_count, ctx[i].fail_count);
	}
	return 0;
}

static void test_concurrent_thermal_client_stress(const char *dev_path, int domain_id)
{
	const int NUM_THREADS = 4;
	pthread_t threads[4];
	struct thermal_client_stress_ctx ctx[4];
	struct stress_thermal thermal;
	int setup;
	int i, total_success = 0, total_fail = 0;

	TEST_START("Concurrent Thermal + Client Operations Stress");

	setup = stress_thermal_init(domain_id, &thermal);
	if (setup != 0) {
		if (setup > 0)
			TEST_SKIP("No usable thermal cooling device for stress");
		return;
	}

	for (i = 0; i < NUM_THREADS; i++) {
		ctx[i].dev_path      = dev_path;
		ctx[i].domain_id     = domain_id;
		ctx[i].iterations    = (g_iterations + 3) / 4;
		ctx[i].success_count = 0;
		ctx[i].fail_count    = 0;
		ctx[i].thermal       = &thermal;
	}

	if (spawn_and_join_thermal_stress(threads, ctx, NUM_THREADS,
						  &total_success, &total_fail) < 0)
		goto restore;

	printf("  Total: %d ok, %d failed\n", total_success, total_fail);

	if (total_fail == 0 && total_success == NUM_THREADS * ctx[0].iterations * 3)
		TEST_PASS("Concurrent thermal + client stress completed without failures");
	else
		TEST_FAIL("Concurrent thermal + client stress had failed or missing operations");
	verify_stress_thermal(&thermal);
restore:
	restore_thermal_state(thermal.base_path, thermal.original_state);
}

/* =========================================================================
 * Frequency read via CPU_PERF_LEVEL_GET ioctl
 * ========================================================================= */

/*
 * test_freq_via_ioctl - validate frequency readback through the ioctl path.
 *
 * For each level:
 *  1. SET the level via CPU_PERF_LEVEL_SET.
 *  2. Poll with CPU_PERF_LEVEL_GET until hardware settles (wait_and_get_actual).
 *  3. Convert the returned level index to kHz using g_level_freqs[] which was
 *     populated from CPU_PERF_LEVELS_GET_AVAILABLE.freq_khz at init.
 *  4. Cross-check the kHz value against scaling_cur_freq (sysfs).
 *
 * This verifies that the CPU_PERF_LEVEL_GET ioctl, the freq_khz table in the
 * kernel, and the sysfs frequency attribute are all consistent.
 */

/* 0: exact readback, 1: unverified but non-fatal, -1: failed readback. */
static int verify_requested_level(int fd, uint32_t target, uint32_t *actual)
{
	uint64_t elapsed;
	int ret;

	if (g_exclusive)
		ret = wait_and_get_actual(fd, target, 500000, &elapsed, actual);
	else
		ret = wait_for_level_min(fd, target, 500000, &elapsed, actual);

	if (ret < 0) {
		if (!domain_cluster_online(g_domain_id)) {
			TEST_WARN("all CPUs in this domain's cluster are offline; "
				  "firmware left the perf level stuck");
			printf("  Requested: %u, Actual: %u after %llu us\n",
			       target, *actual, (unsigned long long)elapsed);
			return 1;
		}
		return -1;
	}
	if (*actual >= g_num_levels)
		return -1;
	if (*actual != target) {
		char msg[128];

		snprintf(msg, sizeof(msg), "Level %u unverified: readback %u may be masked by another vote; use -x on an isolated system",
			 target, *actual);
		TEST_SKIP(msg);
		return 1;
	}
	return 0;
}

static void test_freq_via_ioctl(int fd)
{
	char path[512], buf[128];
	unsigned int checked = 0;

	TEST_START("Frequency Read via CPU_PERF_LEVEL_GET");
	if (policy_attr_path(path, sizeof(path), "scaling_cur_freq") < 0) {
		TEST_SKIP("Cannot resolve domain to a CPU policy for frequency cross-check");
		return;
	}
	for (uint32_t i = 0; i < g_num_levels; i++) {
		uint32_t actual, sysfs_freq;
		int ret;

		if (set_level_with_retry(fd, i) < 0) {
			TEST_FAIL("Failed to set level for frequency cross-check");
			return;
		}
		ret = verify_requested_level(fd, i, &actual);
		if (ret < 0) {
			TEST_FAIL("Frequency readback did not reach requested level");
			return;
		}
		if (ret > 0)
			continue;
		/* Both interfaces query firmware through vm_cpufreq_query_freq_khz(). */
		if (read_sysfs_attr(path, buf, sizeof(buf)) < 0) {
			TEST_SKIP("scaling_cur_freq unavailable for cross-check");
			return;
		}
		if (parse_uint_strict(buf, &sysfs_freq) < 0 ||
		    get_freq_for_level(actual) != sysfs_freq) {
			TEST_FAIL("Ioctl-derived frequency does not match scaling_cur_freq");
			return;
		}
		checked++;
	}
	if (checked) {
		TEST_PASS("Ioctl and sysfs agree for the checked levels");
		printf("  Cross-checked %u/%u levels\n", checked, g_num_levels);
	} else {
		TEST_SKIP("Every level was masked by another vote; use -x on an isolated system");
	}
}

/* =========================================================================
 * OPP table validation test
 * ========================================================================= */

static void test_opp_table_validation(int fd)
{
	struct cpu_perf_levels_available avail;

	TEST_START("OPP Table Validation");
	if (ioctl_get_available(fd, &avail) < 0 || !avail.num_levels ||
	    avail.num_levels > MAX_PERF_LEVELS) {
		TEST_FAIL("Cannot read a valid OPP table");
		return;
	}
	for (uint32_t i = 0; i < avail.num_levels; i++) {
		if (avail.levels[i] != i || !avail.freq_khz[i] ||
		    (i && avail.freq_khz[i] <= avail.freq_khz[i - 1])) {
			TEST_FAIL("OPP indices or frequencies are invalid");
			return;
		}
	}
	TEST_PASS("Advertised OPP table has contiguous indices and increasing frequencies");
}

/* =========================================================================
 * Extended tests — rate limiter, 3-client aggregation, thermal interaction
 * ========================================================================= */

/*
 * test_rate_limit_consecutive - verify that a second SET ioctl arriving
 * within transition_latency_us of the first is rejected with -EAGAIN.
 *
 * The first SET arms last_freq_change. The second SET, issued immediately
 * without any sleep, must hit the rate limiter if rate_limit=1 is active
 * and the scheduler has not caused enough delay to expire the window.
 * Both outcomes (EAGAIN or success due to scheduler delay) are valid;
 * only an unexpected errno is a hard failure.
 */
static void test_rate_limit_consecutive(int fd)
{
	struct cpu_perf_level_req req;
	int ret;

	TEST_START("Rate Limit — Consecutive SET Rejected");

	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	/* First SET: succeeds unconditionally (last_freq_change == 0) */
	req.level = g_min_level;
	if (ioctl(fd, CPU_PERF_LEVEL_SET, &req) < 0) {
		if (errno == EAGAIN) {
			TEST_SKIP("Rate limiter active from prior test state; skipping");
			return;
		}
		TEST_FAIL("First SET failed unexpectedly");
		printf("  errno: %d (%s)\n", errno, strerror(errno));
		return;
	}

	/* Second SET immediately — should be rate-limited */
	req.level = g_max_level;
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	if (ret < 0 && errno == EAGAIN) {
		TEST_PASS("Second SET within rate-limit window correctly returns EAGAIN");
	} else if (ret == 0) {
		TEST_SKIP("Second SET succeeded; no rate-limit rejection was observed");
	} else {
		TEST_FAIL("Second SET returned unexpected error");
		printf("  errno: %d (%s)\n", errno, strerror(errno));
	}
}

/*
 * test_rate_limit_window_expires - after sleeping longer than
 * transition_latency_us, the next SET must succeed.
 */
static void test_rate_limit_window_expires(int fd)
{
	struct cpu_perf_level_req req;
	struct cpu_perf_transition_latency lat = {0};
	useconds_t sleep_us;
	int ret;

	TEST_START("Rate Limit — Window Expiry Allows Next SET");

	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	/*
	 * Query the driver's effective transition_latency_us so the sleep is
	 * sized to the actual rate-limit window rather than a hard-coded value.
	 * Sleep at least 2x the latency to give the window comfortable margin
	 * and clamp to 1 s so a misconfigured firmware cannot stall the test.
	 */
	if (ioctl(fd, CPU_PERF_TRANSITION_LATENCY_GET, &lat) == 0 && lat.latency_us > 0)
		sleep_us = (lat.latency_us > 500000U) ? 1000000U
						      : (useconds_t)(lat.latency_us * 2U);
	else
		sleep_us = 30000; /* fallback: 30 ms — covers DEFAULT_TRANSITION_LATENCY_US (10 ms) */

	req.level = g_min_level;
	if (ioctl(fd, CPU_PERF_LEVEL_SET, &req) < 0) {
		if (errno == EAGAIN) {
			TEST_SKIP("Could not arm rate-limit window; previous SET is still rate-limited");
			return;
		}
		TEST_FAIL("Failed to arm rate-limit window");
		printf("  errno: %d (%s)\n", errno, strerror(errno));
		return;
	}

	usleep(sleep_us);

	req.level = g_max_level;
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	if (ret == 0) {
		TEST_PASS("SET after rate-limit window expiry succeeds");
		printf("  transition_latency_us=%u, slept %u us\n",
		       lat.latency_us, (unsigned int)sleep_us);
	} else if (ret < 0 && errno == EAGAIN) {
		TEST_FAIL("SET still rejected after rate-limit window — driver did not clear last_freq_change");
		printf("  transition_latency_us=%u, slept %u us\n",
		       lat.latency_us, (unsigned int)sleep_us);
	} else {
		TEST_FAIL("SET failed with unexpected error");
		printf("  errno: %d (%s)\n", errno, strerror(errno));
	}
}

/*
 * test_thermal_bypasses_rate_limit - validate the urgent=true driver fix.
 *
 * Arms the rate limiter via a client SET, then immediately writes to the
 * thermal cur_state sysfs attribute.  Before the fix, the thermal callback
 * would block on the rate limiter and return -EAGAIN through sysfs write(2).
 * With the fix it must succeed unconditionally.
 */
static void test_thermal_bypasses_rate_limit(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	struct cpu_perf_level_req req = { .level = g_max_level };
	char path[640], buf[32];
	uint64_t start, end, elapsed;
	uint32_t actual;
	int thermal_fd = -1, len, err;
	ssize_t written;

	TEST_START("Thermal Write Bypasses Rate Limiter");
	if (!rate_limit_test_ready() || thermal_ctx_init(dev_path, domain_id, &ctx) < 0)
		return;
	if (thermal_ctx_set_state(&ctx, 0) < 0) {
		thermal_write_error("Cannot clear thermal cap for bypass test");
		goto cleanup;
	}
	if (set_level_with_retry(ctx.fd, g_min_level) < 0 ||
	    wait_and_get_actual(ctx.fd, g_min_level, 500000, &elapsed, &actual) < 0) {
		TEST_FAIL("Cannot establish minimum baseline for bypass test");
		goto cleanup;
	}
	/* Open and format before arming; avoid setup work in the timed window. */
	snprintf(path, sizeof(path), "%s/cur_state", ctx.base_path);
	thermal_fd = open(path, O_WRONLY);
	if (thermal_fd < 0) {
		thermal_write_error("Cannot open thermal cur_state for bypass test");
		goto cleanup;
	}
	len = snprintf(buf, sizeof(buf), "%u\n", ctx.max_state);
	start = get_time_us();
	if (ioctl(ctx.fd, CPU_PERF_LEVEL_SET, &req) < 0) {
		TEST_FAIL("High SET failed to arm thermal bypass test");
		goto cleanup;
	}
	/* Keep the high vote active so the cap must cause a real transition. */
	ctx.state_modified = 1;
	written = write(thermal_fd, buf, (size_t)len);
	err = written < 0 ? errno : EIO;
	end = get_time_us();
	if (written != len) {
		errno = err;
		thermal_write_error("Thermal write failed while a high vote was active");
		goto cleanup;
	}
	if (wait_and_get_actual(ctx.fd, g_min_level, 500000, &elapsed, &actual) < 0) {
		TEST_FAIL("Thermal cap did not lower the high vote");
		goto cleanup;
	}
	/* Includes SET duration, so this is a conservative bound on the window. */
	if (end - start >= g_transition_latency_us)
		TEST_SKIP("Thermal cap applied, but elapsed time cannot prove rate-limit bypass");
	else
		TEST_PASS("Thermal cap changed frequency inside the active rate-limit window");
cleanup:
	if (thermal_fd >= 0)
		close(thermal_fd);
	thermal_ctx_cleanup(&ctx);
}

/*
 * test_three_client_aggregation - three clients with distinct level votes.
 *
 * Verifies max-wins aggregation at each step as clients are closed in
 * descending vote order: all three active → highest closes → mid closes.
 */
static void test_three_client_aggregation(const char *dev_path)
{
	int fds[3];
	uint32_t levels[3];

	TEST_START("Three-Client Aggregation with Sequential SET-to-Lower");


	if (g_num_levels < 3) {
		TEST_SKIP("Need at least 3 levels; skipping");
		return;
	}

	if (open_clients(dev_path, fds, 3, "Failed to open clients") < 0)
		return;

	levels[0] = g_min_level;
	levels[1] = g_min_level + (g_max_level - g_min_level) / 2;
	levels[2] = g_max_level;

	/*
	 * Driver uses sticky-last-value semantics (userspace-governor model):
	 * close() does NOT push a new level to firmware. To release a high
	 * vote, the client must SET to a lower level before closing.
	 * set_level_with_retry handles EAGAIN internally.
	 * check_level_async polls for up to 500 ms for firmware to settle.
	 */
	if (set_level_with_retry(fds[0], levels[0]) < 0) {
		TEST_FAIL("Failed to set low-vote client level");
		close(fds[2]); close(fds[1]); close(fds[0]);
		return;
	}
	if (set_level_with_retry(fds[1], levels[1]) < 0) {
		TEST_FAIL("Failed to set mid-vote client level");
		close(fds[2]); close(fds[1]); close(fds[0]);
		return;
	}
	if (set_level_with_retry(fds[2], levels[2]) < 0) {
		TEST_FAIL("Failed to set highest-vote client level");
		close(fds[2]); close(fds[1]); close(fds[0]);
		return;
	}

	printf("  Votes: low=%u mid=%u high=%u\n",
	       levels[0], levels[1], levels[2]);

	check_level_async(fds[0], adjusted_level(levels[2]), 500000,
			  "Aggregate equals highest vote (3 clients active)",
			  "Aggregate did not match highest vote with 3 clients");

	/* Highest-vote client drops its vote explicitly, then closes. */
	if (set_level_with_retry(fds[2], levels[0]) < 0) {
		TEST_FAIL("Failed to lower high-vote client before close");
		close(fds[2]); close(fds[1]); close(fds[0]);
		return;
	}
	check_level_async(fds[0], adjusted_level(levels[1]), 500000,
			  "Aggregate drops to mid after highest-vote SET-to-lower",
			  "Aggregate did not drop to mid after highest-vote client SET to lower");
	close(fds[2]);

	/* Mid-vote client drops its vote explicitly, then closes. */
	if (set_level_with_retry(fds[1], levels[0]) < 0) {
		TEST_FAIL("Failed to lower mid-vote client before close");
		close(fds[1]); close(fds[0]);
		return;
	}
	check_level_async(fds[0], adjusted_level(levels[0]), 500000,
			  "Aggregate drops to min after mid-vote SET-to-lower",
			  "Aggregate did not drop to min after mid-vote client SET to lower");
	close(fds[1]);

	close(fds[0]);
}

/*
 * test_client_vote_released_by_set - verify that explicitly setting a lower
 * level before close drives the aggregate down to the remaining client's vote.
 *
 * The driver uses sticky-last-value semantics (userspace-governor model):
 * close() alone does NOT update firmware — the client must SET to a lower
 * level first.  This test validates that contract.
 */
static void test_client_vote_released_by_set(const char *dev_path)
{
	int fd_high, fd_low;

	TEST_START("Client Vote Released via Explicit SET Before Close");

	fd_high = open(dev_path, O_RDWR);
	if (fd_high < 0) {
		TEST_FAIL("Failed to open high-vote client");
		return;
	}

	fd_low = open(dev_path, O_RDWR);
	if (fd_low < 0) {
		TEST_FAIL("Failed to open low-vote client");
		close(fd_high);
		return;
	}

	set_level_with_retry(fd_low, g_min_level);
	if (set_level_with_retry(fd_high, g_max_level) < 0) {
		TEST_FAIL("Failed to set high-vote client level");
		goto cleanup;
	}

	/* Sanity: aggregate should be at max level with both clients open */
	if (g_min_level != g_max_level) {
		check_level_async(fd_low, adjusted_level(g_max_level), 500000,
				  "Sanity: aggregate at max with both clients open",
				  "Sanity failed: aggregate not at max with both clients open");
	}

	/*
	 * Sticky semantics: fd_high must SET to g_min_level before closing
	 * so the recompute sees the new vote.  The SET drives the drop;
	 * the subsequent close is a no-op for the aggregate.
	 */
	if (set_level_with_retry(fd_high, g_min_level) < 0) {
		TEST_FAIL("Failed to lower high-vote client before close");
		goto cleanup;
	}

	check_level_async(fd_low, adjusted_level(g_min_level), 500000,
			  "Aggregate drops to remaining vote after high-vote SET-to-min",
			  "Aggregate did not drop after high-vote client SET to min");

	close(fd_high);
	fd_high = -1;

cleanup:
	if (fd_high >= 0)
		close(fd_high);
	close(fd_low);
}

/*
 * test_thermal_cap_with_aggregation - thermal cap enforced even when
 * multiple clients all vote above the cap, and remains enforced after one
 * client closes.
 */
static void test_thermal_cap_with_aggregation(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	unsigned int mid_state;
	uint32_t expected_level;
	int fd2 = -1;

	TEST_START("Thermal Cap Enforced Across Client Aggregation");


	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	if (thermal_ctx_init(dev_path, domain_id, &ctx) < 0)
		return;

	fd2 = open(dev_path, O_RDWR);
	if (fd2 < 0) {
		TEST_FAIL("Failed to open second client");
		goto cleanup;
	}

	/* Both clients at max */
	set_client_level(ctx.fd, g_max_level, "thermal_agg_c1");
	set_level_with_retry(fd2, g_max_level);

	/* Intermediate thermal cap: state = half of max_state (at least 1) */
	mid_state = ctx.max_state / 2;
	if (mid_state == 0)
		mid_state = 1;

	if (thermal_ctx_set_state(&ctx, mid_state) < 0) {
		thermal_write_error("Thermal state write failed");
		goto cleanup;
	}

	/* driver maps cur_state N → cap at level (max_state - N) on this platform */
	expected_level = ctx.max_state - mid_state;
	printf("  Both clients at max=%u, thermal state=%u/%u, expected cap=%u\n",
	       g_max_level, mid_state, ctx.max_state, expected_level);

	if (check_level_async(ctx.fd, expected_level, 500000,
			      "Thermal cap enforced when all clients vote above cap",
			      "Thermal cap not enforced with multiple high-voting clients") <= 0)
		goto cleanup;

	/* Close second client — cap must remain enforced */
	close(fd2);
	fd2 = -1;

	if (get_level_and_check(ctx.fd, expected_level,
				"Thermal cap maintained after high-vote client closes",
				"Thermal cap not maintained after high-vote client closes") < 0)
		goto cleanup;

cleanup:
	if (fd2 >= 0)
		close(fd2);
	thermal_ctx_restore_state(&ctx);
	thermal_ctx_cleanup(&ctx);
}

/*
 * test_noop_level_set - setting the same level twice must return success.
 *
 * When the new aggregate equals agg_applied_level, vm_cpufreq_recompute_and_update()
 * returns early with 0 (no SCMI call).  The ioctl must still return 0 to
 * userspace — not -EINVAL or any other error.
 */
static void test_noop_level_set(int fd)
{
	struct cpu_perf_level_req req;
	int ret;

	TEST_START("No-op Level SET (same level repeated)");

	if (set_client_level(fd, g_min_level, "noop_first") < 0) {
		TEST_FAIL("Initial SET failed");
		return;
	}

	usleep(20000); /* let rate-limit window expire */

	req.level = g_min_level;
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	if (ret == 0)
		TEST_PASS("Repeated SET to same level returns success");
	else
		TEST_FAIL("Repeated SET to same level failed unexpectedly");
}

/*
 * test_out_of_range_high - verify that a very large level index (UINT32_MAX)
 * is rejected the same way as num_levels.
 *
 * test_out_of_range_level already tests index == num_levels; this confirms
 * the driver's bounds check also rejects the worst-case value without
 * wrapping, sign-extension, or undefined behaviour.
 */
static void test_out_of_range_high(int fd)
{
	struct cpu_perf_level_req req;
	int ret;

	TEST_START("Out-of-Range Level — UINT32_MAX");

	req.level = UINT32_MAX;
	trace_mark("IOCTL_BEFORE tid=%d fn=test_out_of_range_high cmd=CPU_PERF_LEVEL_SET level=%u\n",
		   tid(), req.level);
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	trace_mark("IOCTL_AFTER tid=%d fn=test_out_of_range_high ret=%d errno=%d\n",
		   tid(), ret, errno);
	if (ret < 0 && errno == EINVAL)
		TEST_PASS("UINT32_MAX level correctly rejected with EINVAL");
	else
		TEST_FAIL("UINT32_MAX level not properly rejected");
}

/*
 * test_get_on_fresh_open - verify that CPU_PERF_LEVEL_GET succeeds on a
 * freshly-opened fd that has never called SET.
 *
 * The driver should return the current hardware frequency level regardless
 * of whether this client has ever made a request.  A fresh fd must not get
 * EINVAL or ENODEV.
 */
static void test_get_on_fresh_open(const char *dev_path)
{
	int fd;
	uint32_t level;

	TEST_START("CPU_PERF_LEVEL_GET on Fresh Open (no prior SET)");

	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Failed to open device");
		return;
	}

	if (get_current_level(fd, &level) == 0) {
		TEST_PASS("GET on fresh fd returns a valid level index");
		printf("  Current level: %u\n", level);
	} else {
		TEST_FAIL("GET on fresh fd failed unexpectedly");
		printf("  errno: %d (%s)\n", errno, strerror(errno));
	}

	close(fd);
}

/*
 * test_repeated_open_close - open and close the device many times to verify
 * there are no fd leaks, kref leaks, or list corruption in the driver.
 *
 * Each iteration opens a fresh fd, performs one GET, and closes.  If the
 * driver has a refcount or list bug it will typically manifest as a crash
 * or hung system after N iterations.
 */
static void test_repeated_open_close(const char *dev_path)
{
	int i, fd;
	uint32_t level; /* populated by get_current_level; not inspected — ioctl success is the test */
	int failures = 0;
	const int iterations = 50;

	TEST_START("Repeated Open/GET/Close (kref and list stability)");

	for (i = 0; i < iterations; i++) {
		fd = open(dev_path, O_RDWR);
		if (fd < 0) {
			failures++;
			continue;
		}
		if (get_current_level(fd, &level) < 0)
			failures++;
		close(fd);
	}

	if (failures == 0)
		TEST_PASS("50 open/GET/close cycles completed without error");
	else {
		TEST_FAIL("Some open/GET/close cycles failed");
		printf("  Failures: %d / %d\n", failures, iterations);
	}
}

/* =========================================================================
 * Additional coverage tests — ioctl validation, fault injection, roundtrip
 * ========================================================================= */

/*
 * test_wrong_ioctl_size - verify that a known ioctl cmd with wrong payload
 * size is rejected with -EINVAL.
 *
 * The driver checks _IOC_SIZE(cmd) against the expected struct size for each
 * command.  Fabricate a cmd with the right magic and number but a mismatched
 * size field.
 */
static void test_wrong_ioctl_size(int fd)
{
	int ret;
	uint64_t big_buf = 0;
	unsigned int bad_cmd;

	TEST_START("Wrong ioctl Payload Size Rejected");

	/*
	 * Construct a SET cmd with doubled size: magic=0xBB, nr=1,
	 * dir=_IOC_WRITE, size=sizeof(uint64_t) instead of sizeof(struct cpu_perf_level_req).
	 */
	bad_cmd = _IOC(_IOC_WRITE, VM_CPUFREQ_IOC_MAGIC, 1, sizeof(uint64_t));

	trace_mark("IOCTL_BEFORE tid=%d fn=test_wrong_ioctl_size cmd=0x%x\n",
		   tid(), bad_cmd);
	ret = ioctl(fd, bad_cmd, &big_buf);
	trace_mark("IOCTL_AFTER tid=%d fn=test_wrong_ioctl_size ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == EINVAL) {
		TEST_PASS("Wrong payload size correctly rejected with EINVAL");
	} else if (ret < 0 && errno == ENOTTY) {
		TEST_PASS("Wrong payload size rejected with ENOTTY (cmd not recognized)");
	} else {
		TEST_FAIL("Wrong payload size not properly rejected");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}
}

/*
 * test_valid_magic_invalid_nr - verify that a valid IOC_MAGIC (0xBB) with
 * an unsupported ioctl number returns -ENOTTY.
 */
static void test_valid_magic_invalid_nr(int fd)
{
	int ret;
	uint32_t dummy = 0;
	unsigned int bad_cmd = _IOW(VM_CPUFREQ_IOC_MAGIC, 99, uint32_t);

	TEST_START("Valid Magic with Invalid ioctl Number");

	trace_mark("IOCTL_BEFORE tid=%d fn=test_valid_magic_invalid_nr cmd=0x%x\n",
		   tid(), bad_cmd);
	ret = ioctl(fd, bad_cmd, &dummy);
	trace_mark("IOCTL_AFTER tid=%d fn=test_valid_magic_invalid_nr ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == ENOTTY) {
		TEST_PASS("Valid magic + invalid nr correctly returns ENOTTY");
	} else {
		TEST_FAIL("Valid magic + invalid nr not properly rejected");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}
}

/*
 * test_null_argp - verify that passing NULL as the ioctl argument pointer
 * returns -EFAULT (from copy_from_user / copy_to_user).
 */
static void test_null_argp(int fd)
{
	int ret;

	TEST_START("NULL Argument Pointer Returns EFAULT");

	trace_mark("IOCTL_BEFORE tid=%d fn=test_null_argp cmd=CPU_PERF_LEVEL_GET argp=NULL\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_LEVEL_GET, NULL);
	trace_mark("IOCTL_AFTER tid=%d fn=test_null_argp cmd=CPU_PERF_LEVEL_GET ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == EFAULT) {
		TEST_PASS("NULL argp for GET correctly returns EFAULT");
	} else {
		TEST_FAIL("NULL argp for GET did not return EFAULT");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}

	trace_mark("IOCTL_BEFORE tid=%d fn=test_null_argp cmd=CPU_PERF_LEVEL_SET argp=NULL\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, NULL);
	trace_mark("IOCTL_AFTER tid=%d fn=test_null_argp cmd=CPU_PERF_LEVEL_SET ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == EFAULT) {
		TEST_PASS("NULL argp for SET correctly returns EFAULT");
	} else {
		TEST_FAIL("NULL argp for SET did not return EFAULT");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}

	trace_mark("IOCTL_BEFORE tid=%d fn=test_null_argp cmd=CPU_PERF_LEVELS_GET_AVAILABLE argp=NULL\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_LEVELS_GET_AVAILABLE, NULL);
	trace_mark("IOCTL_AFTER tid=%d fn=test_null_argp cmd=CPU_PERF_LEVELS_GET_AVAILABLE ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == EFAULT) {
		TEST_PASS("NULL argp for GET_AVAILABLE correctly returns EFAULT");
	} else {
		TEST_FAIL("NULL argp for GET_AVAILABLE did not return EFAULT");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}

	trace_mark("IOCTL_BEFORE tid=%d fn=test_null_argp cmd=CPU_PERF_TRANSITION_LATENCY_GET argp=NULL\n",
		   tid());
	ret = ioctl(fd, CPU_PERF_TRANSITION_LATENCY_GET, NULL);
	trace_mark("IOCTL_AFTER tid=%d fn=test_null_argp cmd=CPU_PERF_TRANSITION_LATENCY_GET ret=%d errno=%d\n",
		   tid(), ret, errno);

	if (ret < 0 && errno == EFAULT) {
		TEST_PASS("NULL argp for TRANSITION_LATENCY_GET correctly returns EFAULT");
	} else {
		TEST_FAIL("NULL argp for TRANSITION_LATENCY_GET did not return EFAULT");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}
}

/*
 * test_set_get_roundtrip_all_levels - for every valid level index, SET it
 * and verify GET returns the same index.
 *
 * This exhaustively validates the freq-to-index and index-to-freq mappings in
 * the driver.  Unlike test_freq_via_ioctl (which also checks sysfs), this test
 * focuses purely on the ioctl roundtrip without sysfs dependency.
 */
static void test_set_get_roundtrip_all_levels(int fd)
{
	unsigned int checked = 0, masked = 0;
	int failures = 0;

	TEST_START("SET/GET Roundtrip Ascending and Descending");
	if (!g_num_levels) {
		TEST_FAIL("No levels available for roundtrip");
		return;
	}
	for (uint32_t step = 0; step < 2 * g_num_levels; step++) {
		uint32_t level = step < g_num_levels ? step : 2 * g_num_levels - step - 1;
		uint32_t actual = 0;
		int ret;

		if (set_level_with_retry(fd, level) < 0) {
			failures++;
			continue;
		}
		ret = verify_requested_level(fd, level, &actual);
		if (ret < 0) {
			printf("  Requested %u, readback %u\n", level, actual);
			failures++;
		} else if (ret > 0) {
			masked++;
		} else {
			checked++;
		}
	}
	printf("  Exact transitions: %u; unverified: %u; failed: %d\n",
	       checked, masked, failures);
	if (failures)
		TEST_FAIL("Some levels failed SET/GET roundtrip");
	else if (!masked)
		TEST_PASS("Every level roundtrips exactly in both directions");
	else if (checked)
		TEST_PASS("Observable levels roundtrip exactly; remaining transitions skipped");
	else
		TEST_SKIP("Every transition was masked by another vote; use -x on an isolated system");
}

/*
 * test_open_rdonly_set_behavior - verify behavior of SET ioctl on O_RDONLY fd.
 *
 * The misc-device ioctl path does not enforce file mode for write operations
 * (this is by design -- the kernel does not gate _IOC_WRITE ioctls on
 * O_WRONLY/O_RDWR open flags).  This test documents the current behavior:
 * if the driver does not check f_mode, the SET will succeed even on an
 * O_RDONLY fd.  Either outcome is recorded; only an unexpected errno is FAIL.
 */
static void test_open_rdonly_set_behavior(const char *dev_path)
{
	int fd;
	struct cpu_perf_level_req req;
	int ret;

	TEST_START("SET Behavior on O_RDONLY File Descriptor");

	fd = open(dev_path, O_RDONLY);
	if (fd < 0) {
		TEST_FAIL("Failed to open device O_RDONLY");
		printf("  Error: %s\n", strerror(errno));
		return;
	}

	req.level = g_min_level;
	ret = ioctl(fd, CPU_PERF_LEVEL_SET, &req);
	if (ret == 0) {
		TEST_PASS("SET on O_RDONLY fd succeeds (driver does not gate on f_mode)");
	} else if (ret < 0 && (errno == EACCES || errno == EBADF)) {
		TEST_PASS("SET on O_RDONLY fd rejected (driver enforces write permission)");
	} else if (ret < 0 && errno == EAGAIN) {
		TEST_PASS("SET on O_RDONLY fd rate limited (fd mode is permitted)");
	} else {
		TEST_FAIL("SET on O_RDONLY fd returned unexpected error");
		printf("  ret=%d errno=%d (%s)\n", ret, errno, strerror(errno));
	}

	/* Verify GET still works on O_RDONLY fd */
	{
		uint32_t level;

		if (get_current_level(fd, &level) == 0)
			TEST_PASS("GET on O_RDONLY fd works correctly");
		else
			TEST_FAIL("GET on O_RDONLY fd failed unexpectedly");
	}

	close(fd);
}

/*
 * test_concurrent_open_close_with_ioctl - race open/close against ioctl
 * on separate threads to verify kref and list handling under contention.
 *
 * Thread A repeatedly opens, performs one SET, then closes.
 * Thread B holds an fd open and continuously does GETs.
 * This stress-tests the client_list manipulation and kref_get/put paths.
 */
struct open_close_race_ctx {
	const char *dev_path;
	int iterations;
	int failures;
};

static void *thread_open_close_racer(void *arg)
{
	struct open_close_race_ctx *ctx = (struct open_close_race_ctx *)arg;
	int i;

	tls_seed_rand(42);
	for (i = 0; i < ctx->iterations; i++) {
		int fd = open(ctx->dev_path, O_RDWR);

		if (fd < 0) {
			ctx->failures++;
			continue;
		}
		if (set_level_with_retry(fd, tls_random_level()) < 0)
			ctx->failures++;
		close(fd);
	}
	return NULL;
}

static void test_concurrent_open_close_with_ioctl(const char *dev_path)
{
	pthread_t racer_thread;
	struct open_close_race_ctx racer_ctx;
	int fd, i, get_failures = 0;
	const int iterations = 100;

	TEST_START("Concurrent Open/Close Racing with Ioctl");

	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Failed to open device for ioctl thread");
		return;
	}

	racer_ctx.dev_path = dev_path;
	racer_ctx.iterations = iterations;
	racer_ctx.failures = 0;

	if (pthread_create(&racer_thread, NULL, thread_open_close_racer,
			   &racer_ctx) != 0) {
		TEST_FAIL("Failed to create racer thread");
		close(fd);
		return;
	}

	/* Continuously GET while the racer is open/set/close-ing */
	for (i = 0; i < iterations; i++) {
		uint32_t level;

		if (get_current_level(fd, &level) < 0)
			get_failures++;
	}

	pthread_join(racer_thread, NULL);
	close(fd);

	printf("  Racer open/close failures: %d / %d\n",
	       racer_ctx.failures, iterations);
	printf("  GET failures during race: %d / %d\n",
	       get_failures, iterations);

	if (racer_ctx.failures == 0 && get_failures == 0)
		TEST_PASS("No failures during concurrent open/close + ioctl race");
	else
		TEST_FAIL("Failures detected during open/close + ioctl race");
}

/*
 * test_thermal_cap_with_zero_vote - verify that when a client holds level 0
 * (lowest vote) and a thermal cap is applied, the aggregate remains at
 * level 0 since min(0_kHz, cap_kHz) = 0_kHz when the client vote maps to
 * the lowest frequency.
 *
 * This is a corner case: thermal cap should not push the frequency above
 * the client vote.
 */
static void test_thermal_cap_with_zero_vote(const char *dev_path, int domain_id)
{
	struct thermal_ctx ctx;
	unsigned int mid_state;

	TEST_START("Thermal Cap Does Not Raise Frequency Above Client Vote");


	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	if (g_floor_level > g_min_level) {
		TEST_INFO("External client floor above min — floor raises aggregate "
			  "regardless of thermal cap; skipping");
		return;
	}

	if (thermal_ctx_init(dev_path, domain_id, &ctx) < 0)
		return;

	/* Client votes level 0 (lowest) */
	if (set_client_level(ctx.fd, g_min_level, "thermal_zero_vote") < 0) {
		TEST_FAIL("Failed to set client to min level");
		goto cleanup;
	}

	/* Apply a mid-range thermal cap (should be above level 0) */
	mid_state = ctx.max_state / 2;
	if (mid_state == 0)
		mid_state = 1;

	if (thermal_ctx_set_state(&ctx, mid_state) < 0) {
		thermal_write_error("Thermal state write failed");
		goto cleanup;
	}

	/*
	 * Expected: level stays at g_min_level.  The aggregate is
	 * min(client_vote_khz, thermal_cap_khz).  Since client voted
	 * freq_table[0] and thermal cap = freq_table[max_state - mid_state]
	 * which is > freq_table[0], the result should be freq_table[0].
	 *
	 * Poll with a timeout: the thermal write triggers a synchronous SCMI
	 * freq_set internally, but perf_ops->freq_get may return stale data
	 * immediately after if the firmware hasn't yet reflected the change.
	 */
	check_level_async(ctx.fd, g_min_level, 500000,
			  "Thermal cap does not raise frequency above client vote of level 0",
			  "Thermal cap unexpectedly raised frequency above client vote");

cleanup:
	thermal_ctx_cleanup(&ctx);
}

/*
 * test_aggregation_unchanged_on_invalid - verify that after a failed SET
 * (out-of-range index), the aggregate level is unchanged.
 *
 * Out-of-range inputs fail before the client vote changes.  The separate
 * rate-limit test below exercises rollback after a valid vote is installed.
 */
static void test_aggregation_unchanged_on_invalid(const char *dev_path)
{
	int fds[2];
	struct cpu_perf_level_req req;
	uint32_t level_before, level_after;
	int ret;

	TEST_START("Aggregation Unchanged After Invalid SET");

	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	if (open_clients(dev_path, fds, 2,
			 "Failed to open clients for rollback test") < 0)
		return;

	/* Client 0 sets a valid mid-level */
	set_level_with_retry(fds[0], g_max_level / 2);

	/* Let it settle */
	{
		uint64_t elapsed;
		uint32_t dummy;

		wait_and_get_actual(fds[0], adjusted_level(g_max_level / 2), 500000,
				    &elapsed, &dummy);
	}

	/* Read the current level (should be mid) */
	if (get_current_level(fds[0], &level_before) < 0) {
		TEST_FAIL("Failed to read level before invalid SET");
		close(fds[0]);
		close(fds[1]);
		return;
	}

	/* Client 1 attempts an invalid SET (out-of-range) */
	req.level = g_num_levels + 100;
	ret = ioctl(fds[1], CPU_PERF_LEVEL_SET, &req);
	if (ret == 0) {
		TEST_FAIL("Invalid SET did not fail (unexpected success)");
		close(fds[0]);
		close(fds[1]);
		return;
	}

	/* Aggregate should be unchanged */
	if (get_current_level(fds[0], &level_after) < 0) {
		TEST_FAIL("Failed to read level after invalid SET");
		close(fds[0]);
		close(fds[1]);
		return;
	}

	if (level_before == level_after) {
		TEST_PASS("Aggregate unchanged after rejected out-of-range input");
		printf("  Level before: %u, after: %u\n", level_before, level_after);
	} else {
		TEST_FAIL("Aggregate changed after rejected out-of-range input");
		printf("  Before: %u, After: %u\n", level_before, level_after);
	}

	close(fds[0]);
	close(fds[1]);
}

/*
 * test_get_available_num_levels_cap - verify that num_levels returned by
 * CPU_PERF_LEVELS_GET_AVAILABLE never exceeds MAX_PERF_LEVELS.
 *
 * The driver caps: avail.num_levels = min(cluster->num_levels, MAX_PERF_LEVELS).
 * This ensures userspace cannot be tricked into reading beyond the fixed array.
 */
static void test_get_available_num_levels_cap(int fd)
{
	struct cpu_perf_levels_available avail;
	int ret;

	TEST_START("GET_AVAILABLE num_levels Capped to MAX_PERF_LEVELS");

	ret = ioctl_get_available(fd, &avail);
	if (ret < 0) {
		TEST_FAIL("CPU_PERF_LEVELS_GET_AVAILABLE failed");
		return;
	}

	if (avail.num_levels <= MAX_PERF_LEVELS) {
		TEST_PASS("num_levels within bounds");
		printf("  num_levels=%u (max=%u)\n", avail.num_levels, MAX_PERF_LEVELS);
	} else {
		TEST_FAIL("num_levels exceeds MAX_PERF_LEVELS — buffer overflow risk");
		printf("  num_levels=%u > MAX_PERF_LEVELS=%u\n",
		       avail.num_levels, MAX_PERF_LEVELS);
	}
}

/*
 * test_transition_latency_reasonable_range - verify that the transition
 * latency is within a sane range (1 us .. 100000 us).
 *
 * Values outside this range likely indicate a unit conversion bug in the
 * driver (e.g., returning nanoseconds instead of microseconds, or vice versa).
 */
static void test_transition_latency_reasonable_range(int fd)
{
	struct cpu_perf_transition_latency lat;
	int ret;

	TEST_START("Transition Latency in Reasonable Range");

	memset(&lat, 0, sizeof(lat));
	ret = ioctl(fd, CPU_PERF_TRANSITION_LATENCY_GET, &lat);
	if (ret < 0) {
		TEST_FAIL("TRANSITION_LATENCY_GET failed");
		return;
	}

	if (lat.latency_us >= 1 && lat.latency_us <= 100000) {
		TEST_PASS("Transition latency is in reasonable range (1..100000 us)");
		printf("  latency_us=%u\n", lat.latency_us);
	} else if (lat.latency_us == 0) {
		TEST_FAIL("Transition latency is 0 — SCMI may not be providing a value");
	} else {
		TEST_FAIL("Transition latency outside reasonable range — possible unit bug");
		printf("  latency_us=%u (expected 1..100000)\n", lat.latency_us);
	}
}

/*
 * test_sticky_close_holds_level - document and validate sticky-last-value
 * semantics on close.
 *
 * Closing a client WITHOUT a prior SET-to-lower must NOT drop the firmware
 * level.  Firmware keeps the last-applied frequency until the next explicit
 * SET or thermal cdev event.  This is the same contract as cpufreq's
 * userspace governor (sticky last value).
 */
static void test_sticky_close_holds_level(const char *dev_path)
{
	int fd1, fd2;
	uint32_t level_after;

	TEST_START("Sticky Semantics — Close Without SET Preserves Last Applied Level");


	if (g_num_levels < 2) {
		TEST_SKIP("Need at least 2 levels; skipping");
		return;
	}

	fd1 = open(dev_path, O_RDWR);
	if (fd1 < 0) {
		TEST_FAIL("Failed to open first client");
		return;
	}

	fd2 = open(dev_path, O_RDWR);
	if (fd2 < 0) {
		TEST_FAIL("Failed to open second client");
		close(fd1);
		return;
	}

	set_level_with_retry(fd1, g_min_level);
	if (set_level_with_retry(fd2, g_max_level) < 0) {
		TEST_FAIL("Failed to set high-vote client to max");
		goto cleanup;
	}

	check_level_async(fd1, adjusted_level(g_max_level), 500000,
			  "Aggregate at max with high-vote client open",
			  "Aggregate not at max — sanity failure");

	/* Close fd2 WITHOUT a prior SET-to-lower; firmware must stay at max. */
	close(fd2);
	fd2 = -1;

	usleep(100000); /* give driver time to react if it were going to */

	if (get_current_level(fd1, &level_after) < 0) {
		TEST_FAIL("GET failed after high-vote close");
		goto cleanup;
	}

	if (level_after == g_max_level)
		TEST_PASS("Sticky: close without SET-to-lower preserves last-applied level");
	else
		TEST_FAIL("Sticky: level dropped despite no SET-to-lower (sticky semantics broken)");

	printf("  Expected: %u (max), Actual: %u\n", g_max_level, level_after);

cleanup:
	if (fd2 >= 0)
		close(fd2);
	close(fd1);
}

/*
 * run_rate_limit_tests - rate-limiter-specific tests.
 *
 * These tests require rate_limit=1 to be meaningful (they deliberately
 * probe the driver's EAGAIN path and the urgent=true bypass for thermal).
 * They are intentionally excluded from the default "run all" suite (case 5)
 * to avoid spurious failures when rate_limit=0.  Run explicitly via case 6:
 *
 *   modprobe qcom_vm_cpufreq rate_limit=1
 *   test_vm_cpufreq -d <domain> -i <iters> -t 6 -x
 */

/* A rejected high vote must not reappear on a later client's recompute. */
static void test_aggregation_rollback_on_eagain(const char *dev_path)
{
	struct stress_thermal thermal;
	struct cpu_perf_level_req req;
	int fds[2], rejected = 0, setup;
	uint32_t actual;
	uint64_t elapsed;

	TEST_START("Valid SET Rollback After EAGAIN");
	if (!rate_limit_test_ready())
		return;
	setup = stress_thermal_init(g_domain_id, &thermal);
	if (setup < 0)
		return;
	if (thermal.active && thermal.original_state != 0 &&
	    write_thermal_attr(thermal.base_path, "cur_state", 0) < 0) {
		thermal_write_error("Cannot clear thermal cap for rollback test");
		goto restore;
	}
	if (open_clients(dev_path, fds, 2, "Cannot open rollback clients") < 0) {
		TEST_FAIL("Cannot open rollback clients");
		goto restore;
	}
	if (set_level_with_retry(fds[1], g_min_level) < 0) {
		TEST_FAIL("Cannot initialize rollback observer");
		goto close_clients;
	}
	for (int attempt = 0; attempt < 20; attempt++) {
		/* Apply high, then low, so the raw high retry must change the target. */
		if (set_level_with_retry(fds[0], g_max_level) < 0) {
			TEST_FAIL("Cannot establish high baseline for rollback");
			goto close_clients;
		}
		req.level = g_min_level;
		if (ioctl(fds[0], CPU_PERF_LEVEL_SET, &req) < 0) {
			TEST_FAIL("Cannot arm rollback rate-limit window");
			goto close_clients;
		}
		req.level = g_max_level;
		if (ioctl(fds[0], CPU_PERF_LEVEL_SET, &req) < 0) {
			if (errno != EAGAIN) {
				TEST_FAIL("Valid high SET failed with an unexpected error");
				goto close_clients;
			}
			rejected = 1;
			break;
		}
	}
	if (!rejected) {
		TEST_SKIP("Could not obtain EAGAIN; rollback path remains unverified");
		goto close_clients;
	}
	settle_after_set();
	/* Do not overwrite fds[0]'s vote: that would hide a failed rollback. */
	if (set_level_with_retry(fds[1], g_min_level) < 0 ||
	    wait_and_get_actual(fds[1], g_min_level, 500000, &elapsed, &actual) < 0)
		TEST_FAIL("Rejected high vote leaked into a subsequent recomputation");
	else
		TEST_PASS("EAGAIN restored the old vote before the next client recomputed");
close_clients:
	close(fds[0]);
	close(fds[1]);
restore:
	if (thermal.active)
		restore_thermal_state(thermal.base_path, thermal.original_state);
}

static void run_rate_limit_tests(const char *dev_path, int domain_id)
{
	int fd;

	if (!rate_limit_test_ready())
		return;
	printf(COLOR_YELLOW
	       "  Note: these tests are most meaningful with rate_limit=1.\n"
	       "  Load the driver as: modprobe qcom_vm_cpufreq rate_limit=1, then run with -x\n"
	       COLOR_RESET);

	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Cannot open device for rate-limit tests");
		printf(COLOR_RED "  Failed to open %s: %s\n" COLOR_RESET,
		       dev_path, strerror(errno));
		return;
	}

	test_rate_limit_consecutive(fd);
	test_rate_limit_window_expires(fd);

	close(fd);

	test_thermal_bypasses_rate_limit(dev_path, domain_id);
	test_aggregation_rollback_on_eagain(dev_path);
}

static void run_extended_tests(const char *dev_path, int domain_id)
{
	char thermal_base[512];
	unsigned int thermal_saved = 0;
	int thermal_cleared = 0;
	int fd;

	/* Clear thermal cap so multi-client aggregation tests reach all levels */
	if (find_thermal_cooling_device(domain_id, thermal_base,
					sizeof(thermal_base)) == 0 &&
	    read_thermal_uint(thermal_base, "cur_state", &thermal_saved) == 0 &&
	    thermal_saved != 0) {
		thermal_cleared = 1;
		if (write_thermal_attr(thermal_base, "cur_state", 0) == 0) {
			printf(COLOR_YELLOW
			       "  Note: thermal cur_state reset from %u to 0 for testing\n"
			       COLOR_RESET, thermal_saved);
		} else {
			thermal_write_error("Cannot clear thermal cap before test group");
			goto restore;
		}
	}

	fd = open(dev_path, O_RDWR);
	if (fd < 0) {
		TEST_FAIL("Cannot open device for extended tests");
		printf(COLOR_RED "  Failed to open %s: %s\n" COLOR_RESET,
		       dev_path, strerror(errno));
		goto restore;
	}

	test_noop_level_set(fd);
	test_out_of_range_high(fd);
	test_wrong_ioctl_size(fd);
	test_valid_magic_invalid_nr(fd);
	test_null_argp(fd);
	test_set_get_roundtrip_all_levels(fd);
	test_get_available_num_levels_cap(fd);
	test_transition_latency_reasonable_range(fd);

	close(fd);

	test_get_on_fresh_open(dev_path);
	test_repeated_open_close(dev_path);
	test_three_client_aggregation(dev_path);
	test_client_vote_released_by_set(dev_path);
	test_sticky_close_holds_level(dev_path);
	test_thermal_cap_with_aggregation(dev_path, domain_id);
	test_open_rdonly_set_behavior(dev_path);
	test_concurrent_open_close_with_ioctl(dev_path);
	test_thermal_cap_with_zero_vote(dev_path, domain_id);
	test_aggregation_unchanged_on_invalid(dev_path);

restore:
	if (thermal_cleared)
		restore_thermal_state(thermal_base, thermal_saved);
}

/* =========================================================================
 * Basic test suite
 * ========================================================================= */

/*
 * run_thermal_tests - run the three thermal test cases as a group.
 *
 * Called from both run_basic_tests() (as part of the full suite) and
 * run_test() case 3 (standalone thermal run) so the set is defined once.
 */
static void run_thermal_tests(const char *dev_path, int domain_id)
{
	test_thermal_cooling_device_sysfs(domain_id);
	test_thermal_no_active_client(dev_path, domain_id);
	test_thermal_with_active_client(dev_path, domain_id);
	test_thermal_edge_case_no_throttle(dev_path, domain_id);
	test_thermal_intermediate_states(dev_path, domain_id);
}

/*
 * run_level_boundary_tests - exercise min/max level set+readback and
 * out-of-range rejection.  Extracted from run_basic_tests() so the ioctl
 * phase fits on one screen.
 */
static void run_level_boundary_tests(int fd, int num_levels)
{
	uint32_t min_idx = 0;
	uint32_t max_idx = (uint32_t)(num_levels - 1);
	int current;

	printf("\n  Using index range [%u, %u] for testing\n", min_idx, max_idx);

	test_set_level(fd, min_idx);
	current = test_get_level(fd);
	if (current >= 0)
		check_level_result_min(min_idx, (uint32_t)current,
			   "Readback matches minimum level request (or higher via external vote)",
			   "Readback is below the minimum level requested");

	test_set_level(fd, max_idx);
	current = test_get_level(fd);
	if (current >= 0)
		check_level_result(max_idx, (uint32_t)current,
			   "Readback matches maximum level request exactly",
			   "Readback does NOT match maximum level request exactly");

	test_out_of_range_level(fd, (uint32_t)num_levels);
}

/*
 * run_stress_and_sysfs_tests - multi-client, stress, sysfs, and thermal tests.
 * Extracted from run_basic_tests() so the second phase fits on one screen.
 */
/*
 * refresh_floor_level - re-probe the current floor and update g_floor_level.
 *
 * The floor detected at init_device time can become stale if an external
 * client (e.g. vhost-user-scmi) changes or releases its vote. Call this
 * before any test group that uses adjusted_level() so the expectations
 * reflect the current system state.
 *
 * A plain GET cannot tell "a live external client is holding a high vote"
 * apart from "nothing is voting; firmware is just sitting at the last
 * applied value" - the driver's close() is a deliberate no-op (sticky
 * userspace-governor semantics), so a client that voted high and exited
 * leaves the aggregate pinned high with zero live clients behind it. A
 * naive cur > g_min_level check mistakes that inert residue for a real
 * floor, which inflates every later adjusted_level() expectation above
 * what the driver's genuinely-correct max-of-live-clients aggregate will
 * ever reach, causing false FAILs.
 *
 * Disambiguate by actually voting g_min_level from this probe fd: if no
 * other client is live, our vote becomes the new max and the readback
 * follows it down to g_min_level, so the floor is really 0. If a live
 * external client is still holding a higher vote, the aggregate stays
 * pinned above g_min_level despite our lower vote, confirming a real
 * floor. Closing the probe fd afterward is safe either way: sticky
 * semantics mean it never changes the aggregate.
 */
static void refresh_floor_level(const char *dev_path)
{
	int probe_fd;
	uint32_t cur = 0, probed = 0;
	uint64_t elapsed_us = 0;
	uint32_t new_floor = 0;

	if (g_exclusive) {
		g_floor_level = 0;
		return;
	}
	if (g_num_levels <= 1)
		return;

	probe_fd = open(dev_path, O_RDWR);
	if (probe_fd < 0)
		return;

	if (get_current_level(probe_fd, &cur) == 0 && cur > g_min_level) {
		if (set_level_with_retry(probe_fd, g_min_level) != 0) {
			/* SET itself failed; re-read to see where we actually are. */
			get_current_level(probe_fd, &probed);
			new_floor = probed;
		} else if (wait_and_get_actual(probe_fd, g_min_level, 500000,
						&elapsed_us, &probed) != 0 ||
			   probed != g_min_level) {
			new_floor = probed;
		}
	}

	if (new_floor != g_floor_level) {
		printf(COLOR_YELLOW
		       "  Note: floor level changed from %u to %u\n"
		       COLOR_RESET, g_floor_level, new_floor);
		g_floor_level = new_floor;
	}

	close(probe_fd);
}

static void run_stress_and_sysfs_tests(const char *dev_path, int num_levels,
				        int domain_id)
{
	int fd;

	/*
	 * Re-detect the external floor immediately before the multi-client
	 * tests.  An external client (e.g. vhost-user-scmi) that was present
	 * during init_device may have since closed its fd; if so, g_floor_level
	 * is stale and adjusted_level() would produce wrong expectations.
	 */
	refresh_floor_level(dev_path);

	test_multiple_clients(dev_path, (uint32_t)num_levels);
	test_stress_multi_client_aggregation(dev_path, (uint32_t)num_levels);

	fd = open(dev_path, O_RDWR);
	if (fd >= 0) {
		test_stress_random_mixed(fd, domain_id);
		test_concurrent_thermal_client_stress(dev_path, domain_id);
		close(fd);
	}

	test_sysfs_policy_dir(domain_id);
	run_thermal_tests(dev_path, domain_id);
}

/*
 * run_ioctl_phase - open device, run all ioctl + boundary tests, close fd.
 *
 * Separated from run_basic_tests so the thermal setup/teardown wrapping it
 * has a single exit point and always restores thermal state, even if the
 * device cannot be opened.
 *
 * Returns the number of available levels (0 if device open failed).
 */
static int run_ioctl_phase(const char *dev_path)
{
	int fd, original_level, num_levels;

	fd = test_open_device(dev_path);
	if (fd < 0)
		return 0;

	original_level = test_get_level(fd);
	num_levels = test_get_available_levels(fd);

	if (num_levels > 0) {
		/*
		 * Re-probe the external/firmware floor right before the tests
		 * that rely on adjusted_level(). The floor detected during
		 * init_device() can be stale: the firmware powers on at the
		 * highest level and an external SCMI client (vhost-user-scmi)
		 * may raise or drop its vote between init and now. Refreshing
		 * here keeps the adjusted_level() expectations in sync with the
		 * current aggregate so set/readback checks don't false-FAIL.
		 */
		refresh_floor_level(dev_path);
		test_freq_via_ioctl(fd);
		test_opp_table_validation(fd);
		test_set_get_roundtrip_all_levels(fd);
		run_level_boundary_tests(fd, num_levels);
	}

	test_transition_latency_ioctl(fd);
	test_invalid_ioctl(fd);

	if (original_level >= 0)
		set_level_with_retry(fd, (uint32_t)original_level);

	/* Drop this fd's vote before multi-client / stress tests. */
	close(fd);
	return num_levels;
}

static void run_basic_tests(int domain_id)
{
	char dev_path[256];
	char thermal_base[512];
	unsigned int thermal_saved = 0;
	int thermal_cleared = 0;
	int num_levels;

	snprintf(dev_path, sizeof(dev_path), "/dev/cpu-freq-domain%d", domain_id);
	trace_mark("BASIC_TESTS_START tid=%d domain=%d dev=%s\n",
		   tid(), domain_id, dev_path);

	/*
	 * Clear any active thermal cap so all frequency levels are accessible.
	 * Without this, a pre-existing constraint (e.g. from the thermal daemon)
	 * silently caps every SET to the thermal floor, causing level-readback
	 * failures even though the ioctl returns 0.
	 */
	if (find_thermal_cooling_device(domain_id, thermal_base,
					sizeof(thermal_base)) == 0 &&
	    read_thermal_uint(thermal_base, "cur_state", &thermal_saved) == 0 &&
	    thermal_saved != 0) {
		thermal_cleared = 1;
		if (write_thermal_attr(thermal_base, "cur_state", 0) == 0) {
			printf(COLOR_YELLOW
			       "  Note: thermal cur_state reset from %u to 0 for testing\n"
			       COLOR_RESET, thermal_saved);
		} else {
			thermal_write_error("Cannot clear thermal cap before test group");
			goto restore;
		}
	}

	/*
	 * run_ioctl_phase always returns (even if the device cannot be opened)
	 * so the thermal restore below is never skipped.
	 */
	refresh_floor_level(dev_path);
	num_levels = run_ioctl_phase(dev_path);

	run_stress_and_sysfs_tests(dev_path, num_levels, domain_id);
	trace_mark("BASIC_TESTS_END tid=%d domain=%d\n", tid(), domain_id);

restore:
	if (thermal_cleared)
		restore_thermal_state(thermal_base, thermal_saved);
}

/* =========================================================================
 * Menu / main
 * ========================================================================= */

static void print_summary(void)
{
	int total = tests_passed + tests_failed;

	printf("\n");
	printf("========================================\n");
	printf("           TEST SUMMARY\n");
	printf("========================================\n");
	printf("Total Tests:  %d\n", total);
	printf(COLOR_GREEN "Passed:       %d\n" COLOR_RESET, tests_passed);
	printf(COLOR_RED "Failed:       %d\n" COLOR_RESET, tests_failed);
	printf(COLOR_YELLOW "Skipped:      %d\n" COLOR_RESET, tests_skipped);
	printf("Success Rate: %.1f%%\n",
	       total > 0 ? (100.0 * tests_passed / total) : 0.0);
	printf("========================================\n");

	if (tests_failed)
		printf(COLOR_RED "\n✗ SOME TESTS FAILED\n" COLOR_RESET);
	else if (!tests_passed)
		printf(COLOR_YELLOW "\nNo checks passed; requested coverage was not exercised.\n" COLOR_RESET);
	else if (tests_skipped)
		printf(COLOR_YELLOW "\nExecuted checks passed; skipped checks remain unverified.\n" COLOR_RESET);
	else
		printf(COLOR_GREEN "\n✓ ALL EXECUTED CHECKS PASSED\n" COLOR_RESET);
}

/*
 * run_concurrent_tests - run all thread-based concurrency tests.
 *
 * Called from run_test() case 5 ("run all") and case 2 so the set is defined once.
 */
static void run_concurrent_tests(void)
{
	run_thread_test("Concurrent Rapid Level Changes",
			thread_rapid_changes, 5);
	run_thread_test("Concurrent Read Operations",
			thread_continuous_reads, 8);
	run_thread_test("Mixed Concurrent Operations",
			thread_mixed_operations, 6);
}

/*
 * run_domains - discover and test every /dev/cpu-freq-domainN that exists.
 *
 * Probes domain 0..31. For each domain whose device node exists, re-initialises
 * the global state (g_domain_id, g_dev_path, level table) and runs either the
 * basic suite or the full suite. Per-domain pass/fail/skip counts are
 * accumulated in the global test counters so the final summary reflects all
 * domains.
 *
 * Thread safety: this function mutates g_domain_id, g_dev_path, g_num_levels,
 * g_max_level, g_min_level, and g_level_freqs.  It is safe to call only from
 * the main thread.  All spawned threads are joined before globals are modified
 * for the next domain — no concurrent access occurs.
 */
static void run_domains(int basic_only)
{
	int saved_domain = g_domain_id;
	char saved_path[sizeof(g_dev_path)];
	int domains_found = 0;
	int d;

	memcpy(saved_path, g_dev_path, sizeof(saved_path));

	for (d = 0; d < 32; d++) {
		char path[256];
		int fd;

		snprintf(path, sizeof(path), "/dev/cpu-freq-domain%d", d);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		close(fd);
		domains_found++;

		printf(COLOR_CYAN "\n>>> Domain %d (%s) <<<\n" COLOR_RESET, d, path);

		/* Switch globals so all helpers use this domain. */
		g_domain_id = d;
		snprintf(g_dev_path, sizeof(g_dev_path), "%s", path);

		if (init_device(d) != 0) {
			TEST_FAIL("Domain initialization failed during all-domain run");
			printf(COLOR_RED "  Skipping domain %d — init failed\n"
			       COLOR_RESET, d);
			continue;
		}

		run_basic_tests(d);

		if (!basic_only) {
			run_concurrent_tests();
			run_extended_tests(path, d);
		}
	}

	/* Restore original globals. */
	g_domain_id = saved_domain;
	memcpy(g_dev_path, saved_path, sizeof(g_dev_path));
	if (saved_path[0] != '\0')
		init_device(saved_domain); /* restore level table for caller */

	if (domains_found == 0)
		printf(COLOR_RED "  No cpu-freq-domain devices found.\n" COLOR_RESET);
	else
		printf(COLOR_CYAN "\n>>> Tested %d domain(s) <<<\n" COLOR_RESET,
		       domains_found);
}

static void run_all_domains(void)
{
	run_domains(0);
}

static void run_basic_tests_all_domains(void)
{
	run_domains(1);
}

/*
 * run_test - execute a single numbered test suite.
 *
 * Centralises the dispatch logic shared by the default and selected-test
 * paths. Banner strings are printed here so both callers receive them.
 *
 * Returns 0 if @test_num was recognised, -1 otherwise.
 */
static int run_test(int test_num, int domain_id)
{
	switch (test_num) {
	case 1:
		printf(COLOR_CYAN "\n>>> Basic Tests <<<\n" COLOR_RESET);
		run_basic_tests(domain_id);
		break;
	case 2:
		printf(COLOR_CYAN "\n>>> Concurrency Tests <<<\n" COLOR_RESET);
		run_concurrent_tests();
		break;
	case 3:
		printf(COLOR_CYAN "\n>>> Thermal Tests <<<\n" COLOR_RESET);
		run_thermal_tests(g_dev_path, domain_id);
		break;
	case 4:
		printf(COLOR_CYAN "\n>>> Extended Tests <<<\n" COLOR_RESET);
		run_extended_tests(g_dev_path, domain_id);
		break;
	case 5:
		printf(COLOR_CYAN "\n>>> Running ALL Tests on ALL Domains <<<\n" COLOR_RESET);
		run_all_domains();
		break;
	case 6:
		printf(COLOR_CYAN "\n>>> Rate-Limit Tests <<<\n" COLOR_RESET);
		run_rate_limit_tests(g_dev_path, domain_id);
		break;
	default:
		return -1;
	}
	return 0;
}

/*
 * init_device - open g_dev_path, query available levels, populate globals.
 *
 * Shared by both operating modes.  Returns 0 on success, 1 on any failure
 * (error already printed).
 */
static int init_device(int domain_id)
{
	struct cpu_perf_levels_available avail;
	int fd;
	int ret = 1;

	fd = open(g_dev_path, O_RDWR);
	if (fd < 0) {
		printf(COLOR_RED "\nCannot open device: %s\n" COLOR_RESET,
		       strerror(errno));
		printf("Make sure:\n");
		printf("  1. Driver is loaded (modprobe qcom_vm_cpufreq)\n");
		printf("  2. Device node exists (/dev/cpu-freq-domain%d)\n",
		       domain_id);
		printf("  3. You have permission (try sudo)\n");
		return 1;
	}

	if (ioctl_get_available(fd, &avail) < 0) {
		printf(COLOR_RED "Error: Cannot get available levels: %s\n" COLOR_RESET,
		       strerror(errno));
		goto out;
	}

	g_num_levels = avail.num_levels;
	g_min_level  = 0;
	g_policy_cpu = find_policy_cpu(domain_id);

	/* Cap defensively: driver already limits to MAX_PERF_LEVELS but
	 * never trust the kernel to protect a fixed-size userspace array. */
	if (g_num_levels > MAX_PERF_LEVELS)
		g_num_levels = MAX_PERF_LEVELS;

	g_max_level  = (g_num_levels > 0) ? (g_num_levels - 1) : 0;

	memcpy(g_level_freqs, avail.freq_khz,
	       g_num_levels * sizeof(*g_level_freqs));

	/* Query transition latency so ioctl_wait_gap() can pace all calls. */
	{
		struct cpu_perf_transition_latency lat = {0};

		if (ioctl(fd, CPU_PERF_TRANSITION_LATENCY_GET, &lat) == 0 &&
		    lat.latency_us > 0)
			g_transition_latency_us = lat.latency_us;
		else
			g_transition_latency_us = DEFAULT_TRANSITION_LATENCY_US;
	}

	/*
	 * Detect the floor level: distinguish between the firmware's default
	 * state (which our SET can change) and an external client (e.g.
	 * vhost-user-scmi) actively holding a vote above g_min_level.
	 *
	 * Method: try to SET to g_min_level and observe whether the firmware
	 * actually responds.
	 *   - If the level drops to g_min_level  → firmware honored the SET,
	 *     no external floor; restore the previous level and set g_floor_level=0.
	 *   - If the level stays above g_min_level → an external client is
	 *     holding the aggregate; g_floor_level = that level.
	 *
	 * Non-thermal tests use adjusted_level() to avoid false FAILs when an
	 * external floor is present.  Thermal cap tests are exempt: the cap
	 * path uses min_t() which overrides all client votes.
	 */
	g_floor_level = 0;
	if (!g_exclusive && g_num_levels > 1) {
		uint32_t level_before = 0, level_after = 0;

		get_current_level(fd, &level_before);
		if (level_before > g_min_level) {
			uint64_t elapsed = 0;

			set_level_with_retry(fd, g_min_level);
			wait_and_get_actual(fd, g_min_level, 500000,
					    &elapsed, &level_after);
			if (level_after > g_min_level) {
				/* External client prevented the drop */
				g_floor_level = level_after;
				printf(COLOR_YELLOW
				       "  Note: floor level %u detected (external client holds aggregate).\n"
				       "  Non-thermal tests will treat level %u as the minimum achievable.\n"
				       COLOR_RESET, g_floor_level, g_floor_level);
			} else {
				/* Firmware honored the SET — restore previous level */
				if (level_before > g_min_level)
					set_level_with_retry(fd, level_before);
			}
		}
	}

	ret = 0;

out:
	close(fd);
	return ret;
}

/*
 * run_bg_mode - set a level vote and exit.
 *
 * Opens the device, sets @bg_level, verifies the hardware reached it,
 * then closes the fd and exits.  With sticky-close semantics the driver
 * does not push a lower level on close, so the vote persists in
 * agg_applied_freq_khz until the next SET or thermal cdev event.
 *
 * Only needs g_num_levels >= 1.
 *
 * Returns an exit code (0 = success, 1 = failure).
 */
static int run_bg_mode(int domain_id, uint32_t bg_level)
{
	int fd;

	if (bg_level >= g_num_levels) {
		printf(COLOR_RED "Error: Level %u out of range (max %u)\n" COLOR_RESET,
		       bg_level, g_num_levels - 1);
		return 1;
	}

	fd = open(g_dev_path, O_RDWR);
	if (fd < 0) {
		printf(COLOR_RED "Failed to open device: %s\n" COLOR_RESET,
		       strerror(errno));
		return 1;
	}

	printf("Setting domain %d to level %u...\n", domain_id, bg_level);
	if (set_level_with_retry(fd, bg_level) < 0) {
		printf(COLOR_RED "Failed to set level %u: %s\n" COLOR_RESET,
		       bg_level, strerror(errno));
		close(fd);
		return 1;
	}

	/*
	 * Verify the hardware actually reached the requested level.
	 * A thermal cap or other driver constraint can silently reduce the
	 * applied level — the ioctl returns 0 but the hardware never changes.
	 */
	{
		uint32_t actual = 0;
		uint64_t elapsed = 0;

		if (wait_and_get_actual(fd, bg_level, 500000, &elapsed, &actual) != 0) {
			printf(COLOR_YELLOW
			       "  Warning: requested level %u but hardware settled at level %u.\n"
			       "  A thermal cap or power constraint may be active.\n"
			       "  Check: cat /sys/class/thermal/cooling_device*/cur_state\n"
			       COLOR_RESET, bg_level, actual);
		}
	}

	printf(COLOR_GREEN "✓ Level %u set.\n" COLOR_RESET, bg_level);
	close(fd);
	return 0;
}

/*
 * run_test_mode - run the selected test suite, or basic tests by default.
 *
 * Requires g_num_levels >= 2 to exercise min/max level transitions.
 * Returns an exit code (0 = all passed, 1 = any failed).
 */
static int run_test_mode(int domain_id, int auto_test)
{
	int test_num = auto_test > 0 ? auto_test : 1;

	printf("\nTesting device: %s  iterations: %d\n", g_dev_path, g_iterations);
	printf(COLOR_GREEN "✓ Device initialized\n" COLOR_RESET);
	printf("  Available levels: %u (indices %u to %u)\n",
	       g_num_levels, g_min_level, g_max_level);

	if (g_num_levels < 2) {
		printf(COLOR_RED "\nError: Need at least 2 performance levels for testing\n"
		       COLOR_RESET);
		return 1;
	}

	tests_passed = 0;
	tests_failed = 0;
	tests_skipped = 0;
	trace_mark("TEST_MODE_START tid=%d test=%d iters=%d\n",
		   tid(), test_num, g_iterations);
	if (run_test(test_num, domain_id) < 0) {
		printf(COLOR_RED "Error: unknown test number %d\n" COLOR_RESET,
		       test_num);
		return 1;
	}
	print_summary();
	trace_mark("TEST_MODE_END tid=%d passed=%d failed=%d\n",
		   tid(), tests_passed, tests_failed);
	return tests_failed ? 1 : (tests_passed ? 0 : 4);
}

/*
 * run_all_domain_test_mode - run an all-domain suite without assuming domain0
 * exists. Used by the no-argument default and by -t 5.
 */
static int run_all_domain_test_mode(int basic_only)
{
	int test_num = basic_only ? 1 : 5;

	printf("\nTesting all detected cpu-freq domains  iterations: %d\n",
	       g_iterations);
	tests_passed = 0;
	tests_failed = 0;
	tests_skipped = 0;
	trace_mark("TEST_MODE_START tid=%d test=%d iters=%d all_domains=1\n",
		   tid(), test_num, g_iterations);

	if (basic_only) {
		printf(COLOR_CYAN "\n>>> Basic Tests on ALL Domains <<<\n"
		       COLOR_RESET);
		run_basic_tests_all_domains();
	} else {
		printf(COLOR_CYAN "\n>>> Running ALL Tests on ALL Domains <<<\n"
		       COLOR_RESET);
		run_all_domains();
	}

	print_summary();
	trace_mark("TEST_MODE_END tid=%d passed=%d failed=%d\n",
		   tid(), tests_passed, tests_failed);
	return tests_failed ? 1 : (tests_passed ? 0 : 4);
}

/* Parsed command-line arguments. */
struct prog_args {
	int      domain_id;
	int      domain_set;
	int      bg_mode;
	uint32_t bg_level;
	int      auto_test;
};

/*
 * parse_int_arg / parse_uint_arg - safe atoi replacements for CLI arguments.
 *
 * atoi() has undefined behaviour on overflow and returns 0 for invalid input
 * with no way to distinguish from a legitimate "0".  These wrappers use
 * strtol/strtoul, check for parse errors and out-of-range values, and print
 * a message on failure so the user knows what went wrong.
 *
 * Return 0 on success, -1 on failure (*out unchanged on failure).
 */
static int parse_int_arg(const char *s, const char *name, int *out)
{
	char *endp;
	long v;

	errno = 0;
	v = strtol(s, &endp, 10);
	if (errno != 0 || endp == s || *endp != '\0' || v > INT_MAX || v < INT_MIN) {
		fprintf(stderr, "Invalid value for %s: '%s'\n", name, s);
		return -1;
	}
	*out = (int)v;
	return 0;
}

static int parse_uint_arg(const char *s, const char *name, uint32_t *out)
{
	char *endp;
	unsigned long v;

	errno = 0;
	v = strtoul(s, &endp, 10);
	if (errno != 0 || endp == s || *endp != '\0' || v > UINT32_MAX) {
		fprintf(stderr, "Invalid value for %s: '%s'\n", name, s);
		return -1;
	}
	*out = (uint32_t)v;
	return 0;
}

/*
 * parse_args - parse @argc/@argv into @args and update g_iterations.
 *
 * Supports two calling conventions:
 *   flag style : -d domain -l level -i iters -t test  (getopt)
 *   positional : domain_id [iterations [test_num]]
 *
 * Returns 0 on success.
 * Returns 1 if the caller should print usage and exit (unknown flag or -h).
 */
static int parse_args(int argc, char *argv[], struct prog_args *args)
{
	memset(args, 0, sizeof(*args));

	if (argc > 1 && argv[1][0] == '-') {
		int opt;

		while ((opt = getopt(argc, argv, "d:l:i:t:xh")) != -1) {
			switch (opt) {
			case 'd':
				if (parse_int_arg(optarg, "-d domain", &args->domain_id) < 0)
					return 1;
				args->domain_set = 1;
				break;
			case 'l':
				if (parse_uint_arg(optarg, "-l level", &args->bg_level) < 0)
					return 1;
				args->bg_mode = 1;
				break;
			case 'i':
				if (parse_int_arg(optarg, "-i iterations", &g_iterations) < 0)
					return 1;
				break;
			case 't':
				if (parse_int_arg(optarg, "-t test", &args->auto_test) < 0)
					return 1;
				break;
			case 'x':
				g_exclusive = 1;
				break;
			case 'h':
			default:
				return 1;
			}
		}
	} else {
		if (argc > 1) {
			if (parse_int_arg(argv[1], "domain_id", &args->domain_id) < 0)
				return 1;
			args->domain_set = 1;
		}
		if (argc > 2 && parse_int_arg(argv[2], "iterations",  &g_iterations)    < 0) return 1;
		if (argc > 3 && parse_int_arg(argv[3], "test_num",    &args->auto_test)  < 0) return 1;
	}

	if (g_iterations <= 0)
		g_iterations = 50;

	return 0;
}

int main(int argc, char *argv[])
{
	struct prog_args args;
	int ret;

	trace_mark_init();
	srand((unsigned int)time(NULL));

	if (parse_args(argc, argv, &args) != 0) {
		printf("Usage: %s [-d domain_id] [-l level_index] [-t test_num] [-i iterations] [-x]\n",
		       argv[0]);
		printf("  or : %s [domain_id] [iterations] [test_num]\n", argv[0]);
		printf("  default: run basic tests on all detected domains\n");
		printf("  -d: select one domain for basic/selected tests; omitted basic tests all domains\n");
		printf("  -l: set one level on the selected domain; defaults to domain 0 unless -d is used\n");
		printf("  tests: 1=basic, 2=concurrency, 3=thermal, 4=extended, 5=all domains, 6=rate-limit/rollback\n");
		printf("  -x: exclusive control; stop other frequency clients and thermal writers first\n");
		trace_mark_cleanup();
		return 1;
	}

	if (!args.bg_mode &&
	    (args.auto_test == 5 ||
	     (!args.domain_set && (args.auto_test == 0 || args.auto_test == 1)))) {
		ret = run_all_domain_test_mode(args.auto_test != 5);
		trace_mark_cleanup();
		return ret;
	}

	g_domain_id = args.domain_id;
	snprintf(g_dev_path, sizeof(g_dev_path), "/dev/cpu-freq-domain%d", args.domain_id);
	trace_mark("PROG_START tid=%d domain=%d dev=%s\n",
		   tid(), args.domain_id, g_dev_path);

	if (init_device(args.domain_id) != 0) {
		trace_mark_cleanup();
		return 1;
	}

	ret = args.bg_mode ? run_bg_mode(args.domain_id, args.bg_level)
			   : run_test_mode(args.domain_id, args.auto_test);

	trace_mark_cleanup();
	return ret;
}
