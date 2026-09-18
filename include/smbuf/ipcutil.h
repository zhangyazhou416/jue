#ifndef __DADA_IPCUTIL_H
#define __DADA_IPCUTIL_H

#include <stdint.h>
#include <sys/types.h>

/*************************************************************************

   utilities for creation of shared memory and operations on semaphores

  ************************************************************************ */

#define IPCUTIL_PERM 0666 /* default: read/write permissions for all */

/* Key layout produced by IpcBuf::create(key, ...): the sync segment lives at
   `key` and every auxiliary object (connect semaphore, per-reader semaphore
   sets, one shared-memory segment per ring buffer) at key + i*KEY_INCREMENT.
   A DataBlock additionally occupies the whole layout again at key+1 (header
   ring). See ipc_cleanup() for removing an entire layout in one call. */
#define JUE_KEY_INCREMENT 0x00010000

/* Default scan depth for ipc_cleanup() / dada_cleanup: covers a DataBlock
   pair (data ring at key, header ring at key+1) with up to ~50 buffers. */
#define JUE_CLEANUP_DEFAULT_INCREMENTS 64

#ifdef __cplusplus
extern "C" {
#endif

/* allocate size bytes in shared memory with the specified flags and key.
        returns the pointer to the base address and the shmid, id */
void* ipc_alloc(key_t key, size_t size, int flag, int* id);

/* operate on the specified semaphore */
int ipc_semop(int semid, unsigned num, short incr, short flag);

/* Remove every System V IPC object found at key + i*JUE_KEY_INCREMENT for
   i in [0, max_increments). This reclaims the whole IpcBuf::create(key, ...)
   layout — including semaphore sets orphaned by a crashed process, which
   make create() fail with EEXIST and connect() fail forever until removed.
   Safe to call on keys with no IPC objects (removes nothing, returns 0).
   max_increments <= 0 defaults to JUE_CLEANUP_DEFAULT_INCREMENTS, which
   covers a DataBlock pair (data ring at key, header ring at key+1, all
   aux objects) with up to ~50 buffers.
   @returns the number of objects removed. */
int ipc_cleanup(key_t key, int max_increments);

/**
 * @brief operate on the specified semaphore, within the timeout.
 *
 * If the timeout is zero, then the ipc_semop function will be used.
 *
 * @param semid the semaphore identifier on which to operated
 * @param num the semaphore number
 * @param op the semaphore operation
 * @param flag the semaphore operation flags (e.g. IPC_NOWAIT, SEM_UNDO)
 * @param timeout the maximum timeout in nano seconds
 * @return -1 on operation error, 0 if the semaphore operation has completed within the
 * time, +1 if the timeout occurred
 */
int ipc_semtimedop(int semid, short num, short op, short flag, uint64_t timeout);

#ifdef __cplusplus
}
#endif

#endif // __DADA_IPCUTIL_H
