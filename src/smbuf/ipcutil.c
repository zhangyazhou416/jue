#include "smbuf/ipcutil.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>

// #define _DEBUG 1

/* Returns a shared memory block and its shmid */
void* ipc_alloc(key_t key, size_t size, int flag, int* shmid)
{
#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc: key=%x size=%ld flag=%x\n", key, size, flag);
#endif
    int id = shmget(key, size, flag);
    if (id < 0) {
        fprintf(stderr,
                "ipc_alloc: shmget (key=%x, size=%ld, flag=%x) %s\n",
                key,
                size,
                flag,
                strerror(errno));
        return 0;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc: shmid=%d\n", id);
#endif

    void* buf = shmat(id, 0, flag);

    if (buf == (void*)-1) {
        fprintf(stderr,
                "ipc_alloc: shmat (shmid=%d) %s\n"
                "ipc_alloc: after shmget (key=%x, size=%ld, flag=%x)\n",
                id,
                strerror(errno),
                key,
                size,
                flag);
        return 0;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc: shmat=%p\n", buf);
#endif

    if (shmid) {
        *shmid = id;
    }

    return buf;
}

int ipc_semop(int semid, unsigned num, short op, short flag)
{
    struct sembuf semopbuf;

    semopbuf.sem_num = num;
    semopbuf.sem_op = op;
    semopbuf.sem_flg = flag;

    if (semop(semid, &semopbuf, 1) < 0) {
        if (!(flag | IPC_NOWAIT)) {
            perror("ipc_semop: semop");
        }
        return -1;
    }
    return 0;
}

/* Look up (never create) the shm segment or semaphore set at `key` and mark
   it for removal. Returns 1 when an object was removed, 0 when the key held
   no such object. */
static int remove_shm_at(key_t key)
{
    int id = shmget(key, 0, IPCUTIL_PERM);
    if (id < 0) {
        return 0;
    }
    if (shmctl(id, IPC_RMID, 0) < 0) {
        fprintf(stderr, "ipc_cleanup: shmctl(IPC_RMID, shmid=%d): %s\n",
                id, strerror(errno));
        return 0;
    }
    return 1;
}

static int remove_sem_at(key_t key)
{
    int id = semget(key, 0, IPCUTIL_PERM);
    if (id < 0) {
        return 0;
    }
    if (semctl(id, 0, IPC_RMID) < 0) {
        fprintf(stderr, "ipc_cleanup: semctl(IPC_RMID, semid=%d): %s\n",
                id, strerror(errno));
        return 0;
    }
    return 1;
}

int ipc_cleanup(key_t key, int max_increments)
{
    if (max_increments <= 0) {
        max_increments = JUE_CLEANUP_DEFAULT_INCREMENTS;
    }

    int removed = 0;
    for (int i = 0; i < max_increments; ++i) {
        key_t k = (key_t) ((uint32_t) key + (uint32_t) i * JUE_KEY_INCREMENT);
        removed += remove_shm_at(k);
        removed += remove_sem_at(k);
    }
    return removed;
}