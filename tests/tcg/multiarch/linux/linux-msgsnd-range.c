/*
 * msgsnd() must read exactly the message the caller describes.
 *
 * The kernel fetches the message type and then msgsz bytes of text, so
 * the part of the buffer that has to be readable is sizeof(long) + msgsz
 * bytes.  Place the buffer right in front of an unreadable page: a text
 * that runs into it is EFAULT, and a message that ends exactly at the
 * boundary is sent.  This holds for any msgsz, including 0, where only
 * the message type is read.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <unistd.h>

#define TEXT_LEN 16

/* A multiple of any page size, so the boundary is a page boundary. */
#define REGION_SIZE (1024 * 1024)

/* Put a message with @avail readable text bytes at the end of the region. */
static long send_at_end(int q, char *end, size_t avail, size_t msgsz)
{
    long mtype = 1;
    char *buf = end - sizeof(long) - avail;

    memcpy(buf, &mtype, sizeof(mtype));
    memset(buf + sizeof(long), 'x', avail);
    errno = 0;
    return msgsnd(q, buf, msgsz, IPC_NOWAIT);
}

int main(void)
{
    char *map = mmap(NULL, 2 * REGION_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char *end = map + REGION_SIZE;
    int q;

    assert(map != MAP_FAILED);
    assert(mprotect(end, REGION_SIZE, PROT_NONE) == 0);

    q = msgget(IPC_PRIVATE, 0600);
    if (q < 0) {
        /* SysV IPC is not available here. */
        return EXIT_SUCCESS;
    }

    /* The whole text is readable. */
    assert(send_at_end(q, end, TEXT_LEN, TEXT_LEN) == 0);

    /* The text runs into the unreadable page. */
    assert(send_at_end(q, end, TEXT_LEN, TEXT_LEN * 4) == -1);
    assert(errno == EFAULT);

    /* An empty text needs only the message type to be readable. */
    assert(send_at_end(q, end, 0, 0) == 0);

    msgctl(q, IPC_RMID, NULL);
    return EXIT_SUCCESS;
}
