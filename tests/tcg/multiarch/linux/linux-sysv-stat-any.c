/*
 * Test SEM_STAT_ANY, MSG_STAT_ANY and SHM_STAT_ANY.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>

#ifndef SEM_STAT_ANY
#define SEM_STAT_ANY 20
#endif
#ifndef MSG_STAT_ANY
#define MSG_STAT_ANY 13
#endif
#ifndef SHM_STAT_ANY
#define SHM_STAT_ANY 15
#endif

union sem_arg {
    int val;
    struct semid_ds *buf;
    unsigned short *array;
};

typedef int (*ctl_fn)(int idx, int cmd, void *buf);

static int sem_ctl(int idx, int cmd, void *buf)
{
    union sem_arg arg = { .buf = buf };

    return semctl(idx, 0, cmd, arg);
}

static int msg_ctl(int idx, int cmd, void *buf)
{
    return msgctl(idx, cmd, buf);
}

static int shm_ctl(int idx, int cmd, void *buf)
{
    return shmctl(idx, cmd, buf);
}

static const struct {
    ctl_fn ctl;
    int info, stat, stat_any;
    size_t size;
} kinds[] = {
    { sem_ctl, SEM_INFO, SEM_STAT, SEM_STAT_ANY, sizeof(struct semid_ds) },
    { msg_ctl, MSG_INFO, MSG_STAT, MSG_STAT_ANY, sizeof(struct msqid_ds) },
    { shm_ctl, SHM_INFO, SHM_STAT, SHM_STAT_ANY, sizeof(struct shmid_ds) },
};

/* Find the index of @id by trying every index up to the highest in use. */
static int find(int kind, int id, int cmd, void *ds)
{
    union {
        struct seminfo s;
        struct msginfo m;
        struct shm_info h;
    } info;
    int i, max;

    max = kinds[kind].ctl(0, kinds[kind].info, &info);
    assert(max >= 0);
    for (i = 0; i <= max; i++) {
        if (kinds[kind].ctl(i, cmd, ds) == id) {
            return i;
        }
    }
    return -1;
}

/*
 * Room for any of the structures, aligned as they need: QEMU reads the
 * guest buffer through its own structure type.
 */
union ds {
    struct semid_ds s;
    struct msqid_ds m;
    struct shmid_ds h;
    char pad[512];
};

static void test(int mode)
{
    int ids[3], kind, idx;
    union ds ds[3], ds2;

    ids[0] = semget(IPC_PRIVATE, 1, IPC_CREAT | mode);
    ids[1] = msgget(IPC_PRIVATE, IPC_CREAT | mode);
    ids[2] = shmget(IPC_PRIVATE, 4096, IPC_CREAT | mode);
    assert(ids[0] != -1 && ids[1] != -1 && ids[2] != -1);

    for (kind = 0; kind < 3; kind++) {
        assert(kinds[kind].size <= sizeof(ds2));
        /* *_STAT_ANY finds the object even when its mode denies access. */
        memset(&ds[kind], 0xa5, sizeof(ds[kind]));
        idx = find(kind, ids[kind], kinds[kind].stat_any, &ds[kind]);
        assert(idx != -1);
        if (mode) {
            /* With read permission, *_STAT_ANY matches *_STAT. */
            memset(&ds2, 0xa5, sizeof(ds2));
            assert(find(kind, ids[kind], kinds[kind].stat, &ds2) == idx);
            assert(memcmp(&ds[kind], &ds2, kinds[kind].size) == 0);
        }
    }

    assert(semctl(ids[0], 0, IPC_RMID) == 0);
    assert(msgctl(ids[1], IPC_RMID, NULL) == 0);
    assert(shmctl(ids[2], IPC_RMID, NULL) == 0);
}

int main(void)
{
    test(0);
    test(0600);
    return EXIT_SUCCESS;
}
