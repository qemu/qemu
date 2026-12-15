/*
 * A failed msgrcv() must leave the message type in the guest buffer alone,
 * and a successful one must fill it in.
 *
 * The buffer starts with a marker in mtype.  If msgrcv() fails, the kernel
 * never touches the user buffer, so the marker has to survive; copying
 * back whatever the emulator's host-side buffer holds would show up here.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <errno.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>

#define MARKER 0x1234

struct msg {
    long mtype;
    char mtext[16];
};

static void init(struct msg *m)
{
    memset(m, 0, sizeof(*m));
    m->mtype = MARKER;
}

int main(void)
{
    struct msg m;
    int id = msgget(IPC_PRIVATE, IPC_CREAT | 0600);

    assert(id >= 0);

    /* Empty queue. */
    init(&m);
    assert(msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) == -1);
    assert(errno == ENOMSG);
    assert(m.mtype == MARKER);

    /* Message too long for the buffer, without MSG_NOERROR. */
    m.mtype = 7;
    strcpy(m.mtext, "hello");
    assert(msgsnd(id, &m, sizeof("hello"), 0) == 0);
    init(&m);
    assert(msgrcv(id, &m, 2, 0, IPC_NOWAIT) == -1);
    assert(errno == E2BIG);
    assert(m.mtype == MARKER);

    /* No message of the requested type. */
    init(&m);
    assert(msgrcv(id, &m, sizeof(m.mtext), 8, IPC_NOWAIT) == -1);
    assert(errno == ENOMSG);
    assert(m.mtype == MARKER);

    /* A truncated message succeeds and reports its type. */
    init(&m);
    assert(msgrcv(id, &m, 2, 0, IPC_NOWAIT | MSG_NOERROR) == 2);
    assert(m.mtype == 7);
    assert(memcmp(m.mtext, "he", 2) == 0);

    /* So does an empty one. */
    m.mtype = 9;
    assert(msgsnd(id, &m, 0, 0) == 0);
    init(&m);
    assert(msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) == 0);
    assert(m.mtype == 9);

    /* Removed queue. */
    assert(msgctl(id, IPC_RMID, NULL) == 0);
    init(&m);
    assert(msgrcv(id, &m, sizeof(m.mtext), 0, IPC_NOWAIT) == -1);
    assert(errno == EIDRM || errno == EINVAL);
    assert(m.mtype == MARKER);

    return 0;
}
