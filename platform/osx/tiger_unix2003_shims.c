// Mac OS X 10.4: the darwin9 toolchain's static runtime libraries were built
// for 10.5 and reference the UNIX2003 variants, which Tiger's libSystem lacks.
// Forward them to the legacy symbols (this file builds with __DARWIN_UNIX03=0).
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SHIM(m_ret, m_name, m_params, m_args) \
	m_ret m_name##_unix2003 m_params __asm("_" #m_name "$UNIX2003"); \
	m_ret m_name##_unix2003 m_params { return m_name m_args; }

SHIM(int, close, (int fd), (fd))
SHIM(ssize_t, read, (int fd, void *buf, size_t n), (fd, buf, n))
SHIM(ssize_t, write, (int fd, const void *buf, size_t n), (fd, buf, n))
SHIM(int, fputs, (const char *s, FILE *f), (s, f))
SHIM(size_t, fwrite, (const void *p, size_t s, size_t n, FILE *f), (p, s, n, f))
SHIM(char *, strerror, (int e), (e))
SHIM(int, nanosleep, (const struct timespec *a, struct timespec *b), (a, b))
SHIM(int, pthread_cond_init, (pthread_cond_t *c, const pthread_condattr_t *a), (c, a))
SHIM(int, pthread_cond_wait, (pthread_cond_t *c, pthread_mutex_t *m), (c, m))
SHIM(int, pthread_join, (pthread_t t, void **r), (t, r))
SHIM(int, pthread_mutexattr_destroy, (pthread_mutexattr_t *a), (a))

int open_unix2003(const char *path, int flags, ...) __asm("_open$UNIX2003");
int open_unix2003(const char *path, int flags, ...) {
	int mode = 0;
	if (flags & O_CREAT) {
		va_list ap;
		va_start(ap, flags);
		mode = va_arg(ap, int);
		va_end(ap);
	}
	return open(path, flags, mode);
}
