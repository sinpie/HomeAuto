#include "proc.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/poll.h>
#include <time.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

/* The child starts with default signal handling (this program ignores SIGPIPE). */
static int spawn(pid_t *pid, const char *const argv[], posix_spawn_file_actions_t *fa)
{
	posix_spawnattr_t at;
	sigset_t def, none;
	int r;
	posix_spawnattr_init(&at);
	sigemptyset(&def);
	sigaddset(&def, SIGPIPE);
	sigaddset(&def, SIGTERM);
	sigaddset(&def, SIGINT);
	sigaddset(&def, SIGUSR1);
	sigemptyset(&none);
	posix_spawnattr_setsigdefault(&at, &def);
	posix_spawnattr_setsigmask(&at, &none);
	posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
	r = posix_spawnp(pid, argv[0], fa, &at, (char *const *)argv, environ);
	posix_spawnattr_destroy(&at);
	return r;
}

/* A helper (tc, ip, mount, sync) that hangs must not stop the daemon for ever: after RUN_MAX seconds it is killed. */
#define RUN_MAX 15
static double mono_now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int wait_until(pid_t pid, double end)
{
	int st, killed = 0;
	for (;;) {
		pid_t r = waitpid(pid, &st, killed ? 0 : WNOHANG);
		if (r == pid)
			return killed ? -1 : st;
		if (r < 0 && errno != EINTR)
			return -1;
		if (r == 0) {
			if (mono_now() >= end) {
				kill(pid, SIGKILL);
				killed = 1;
				continue;
			}
			struct timespec ts = { 0, 2000000 };
			nanosleep(&ts, NULL);
		}
	}
}

static int wait_for(pid_t pid) { return wait_until(pid, mono_now() + RUN_MAX); }

int run_argv(const char *const argv[])
{
	pid_t pid;
	if (spawn(&pid, argv, NULL))
		return -1;
	return wait_for(pid);
}

int run_sh(const char *cmd)
{
	const char *argv[] = { "sh", "-c", cmd, NULL };
	return run_argv(argv);
}

char *run_capture(const char *cmd)
{
	const char *argv[] = { "sh", "-c", cmd, NULL };
	posix_spawn_file_actions_t fa;
	int p[2];
	pid_t pid;
	char *out = NULL;
	size_t n = 0, cap = 0;
	if (pipe2(p, O_CLOEXEC))
		return NULL;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, p[1], 1);
	int r = spawn(&pid, argv, &fa);
	posix_spawn_file_actions_destroy(&fa);
	close(p[1]);
	if (r) {
		close(p[0]);
		return NULL;
	}
	double end = mono_now() + RUN_MAX;
	for (;;) {
		if (cap - n < 1024) {
			cap = cap ? cap * 2 : 4096;
			char *q = realloc(out, cap + 1);
			if (!q)
				break;
			out = q;
		}
		double left = end - mono_now();
		struct pollfd pf = { .fd = p[0], .events = POLLIN };
		if (left <= 0)
			break;
		int pr = poll(&pf, 1, (int)(left * 1000) + 1);
		if (pr < 0 && errno == EINTR)
			continue;
		if (pr <= 0)
			break;
		ssize_t k = read(p[0], out + n, cap - n);
		if (k < 0 && errno == EINTR)
			continue;
		if (k <= 0)
			break;
		n += (size_t)k;
	}
	close(p[0]);
	wait_until(pid, end);
	if (!out)
		out = malloc(1);
	if (out)
		out[n] = 0;
	return out;
}
