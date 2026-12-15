/*
 * pidfd_send_signal() with a siginfo must accept the guest signal numbers.
 *
 * The kernel rejects the call with EINVAL unless si_signo matches the signal
 * number, so the siginfo has to carry the host number of a signal that QEMU
 * renumbers, such as SIGRTMIN, just like the signal argument does.  A
 * si_signo that differs from the signal must still be rejected.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)

static int send_signal(int pidfd, int sig, int si_signo)
{
    siginfo_t si;

    memset(&si, 0, sizeof(si));
    si.si_signo = si_signo;
    si.si_code = SI_QUEUE;
    si.si_value.sival_int = 42;
    return syscall(SYS_pidfd_send_signal, pidfd, sig, &si, 0);
}

static void check_delivery(int pidfd, int sig)
{
    sigset_t set;
    siginfo_t si;
    struct timespec none = { 0, 0 };

    sigemptyset(&set);
    sigaddset(&set, sig);
    assert(sigprocmask(SIG_BLOCK, &set, NULL) == 0);

    assert(send_signal(pidfd, sig, sig) == 0);

    /* The signal is already pending, so no time needs to pass. */
    memset(&si, 0, sizeof(si));
    assert(sigtimedwait(&set, &si, &none) == sig);
    assert(si.si_signo == sig);
    assert(si.si_code == SI_QUEUE);
    assert(si.si_value.sival_int == 42);
}

int main(void)
{
    int pidfd = syscall(SYS_pidfd_open, getpid(), 0);

    if (pidfd < 0) {
        /* Too old a kernel, or pidfds are not available. */
        printf("pidfd_open: %s, skipping\n", strerror(errno));
        return 0;
    }

    check_delivery(pidfd, SIGUSR1);
    check_delivery(pidfd, SIGRTMIN);

    /* A siginfo that names another signal is still an error. */
    errno = 0;
    assert(send_signal(pidfd, SIGUSR1, SIGUSR2) == -1 && errno == EINVAL);
    return 0;
}

#else

int main(void)
{
    return 0;
}

#endif
