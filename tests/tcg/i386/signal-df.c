/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Test that the direction flag is clear on entry to a signal handler,
 * and that it is restored on return.
 */
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

static const char text[] = "1234567message";
static char buf[17];

static void handler(int sig)
{
    const char *from = text + 7;    /* "message" */
    char *to = buf + 8;
    long len = 7;

    /* If DF is set, this copies "234567m" to buf + 2 instead. */
    asm volatile("rep movsb\n\tcld"
                 : "+S"(from), "+D"(to), "+c"(len) : : "memory", "cc");
}

static void test(int flags)
{
    struct sigaction sa = { .sa_handler = handler, .sa_flags = flags };
    char c[2], *p = c + 1;

    memset(buf, '.', 16);
    assert(sigaction(SIGTRAP, &sa, NULL) == 0);

    /* The handler runs at int3.  DF must be set again for stosb. */
    asm volatile("std\n\tint3\n\tstosb\n\tcld"
                 : "+D"(p) : "a"(0) : "memory", "cc");

    fprintf(stderr, "%s\n", buf);
    assert(strcmp(buf, "........message.") == 0);
    assert(p == c);
}

int main(void)
{
    /* On i386, these use different signal frames. */
    test(0);
    test(SA_SIGINFO);
    return 0;
}
