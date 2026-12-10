/* run.c: see run.h. */
#include "run.h"
#include "log.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OUT_MAX (1 << 20)   /* more output than this is read and dropped */

int run_timeout_pct = 100;

static long long mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void nap_ms(int ms)
{
	struct timespec ts = { 0, (long)ms * 1000000L };
	nanosleep(&ts, NULL);
}

static void child(char *const argv[], enum run_io io, int wr)
{
	setpgid(0, 0);   /* a timeout kills the whole group */
	int null = open("/dev/null", O_RDWR);
	if (io == RUN_CAPTURE) {
		dup2(wr, 1);
		if (null >= 0)
			dup2(null, 2);
	} else if (io == RUN_QUIET && null >= 0) {
		dup2(null, 1);
		dup2(null, 2);
	}
	execvp(argv[0], argv);
	_exit(127);
}

/* Waits for pid until deadline; 1 with *st set, 0 on timeout, -1 when it is not our child. */
static int wait_until(pid_t pid, long long deadline, int *st)
{
	for (int nap = 1;; nap = nap < 10 ? nap + 1 : 10) {
		pid_t r = waitpid(pid, st, WNOHANG);
		if (r == pid)
			return 1;
		if (r < 0 && errno != EINTR)
			return -1;
		if (mono_ms() >= deadline)
			return 0;
		nap_ms(nap);
	}
}

static int read_until(int fd, long long deadline, struct buf *out)
{
	char tmp[4096];
	for (;;) {
		long long rem = deadline - mono_ms();
		if (rem <= 0)
			return 0;
		struct pollfd p = { fd, POLLIN, 0 };
		int r = poll(&p, 1, rem > 1000000 ? 1000000 : (int)rem);
		if (r < 0 && errno == EINTR)
			continue;
		if (r == 0)
			return 0;
		ssize_t n = read(fd, tmp, sizeof tmp);
		if (n < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (n <= 0)
			return 1;
		if (out && out->len + (size_t)n <= OUT_MAX)
			buf_add(out, tmp, (size_t)n);
	}
}

int run_cmd(char *const argv[], int timeout_ms, enum run_io io, struct buf *out)
{
	int st = 0, fds[2] = { -1, -1 };
	while (waitpid(-1, &st, WNOHANG) > 0)   /* a child killed earlier that was still stuck */
		;
	if (out) {
		buf_clear(out);
		buf_add(out, "", 0);
	}
	if (io == RUN_CAPTURE) {
		if (pipe(fds) < 0)
			return -1;
		fcntl(fds[0], F_SETFD, FD_CLOEXEC);
		fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	}
	long long deadline = mono_ms() + (long long)timeout_ms * run_timeout_pct / 100;
	pid_t pid = fork();
	if (pid < 0) {
		if (io == RUN_CAPTURE) {
			close(fds[0]);
			close(fds[1]);
		}
		return -1;
	}
	if (pid == 0)
		child(argv, io, fds[1]);
	int done = 1;
	if (io == RUN_CAPTURE) {
		close(fds[1]);
		done = read_until(fds[0], deadline, out);
		close(fds[0]);
	}
	int w = done ? wait_until(pid, deadline, &st) : 0;
	if (w < 0)
		return -1;
	if (w == 0) {
		kill(-pid, SIGKILL);
		kill(pid, SIGKILL);
		wait_until(pid, mono_ms() + 1000, &st);   /* if not reaped now: on a later call */
		if (out)
			buf_clear(out);
		logmsg("%s did not finish in %d s: killed", argv[0], timeout_ms * run_timeout_pct / 100 / 1000);
		return -1;
	}
	if (WIFEXITED(st))
		return WEXITSTATUS(st);
	return WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
}
