#ifndef __DADA_IPCUTIL_CUDA_H
#define __DADA_IPCUTIL_CUDA_H

#include <cuda_runtime.h>
#include <sys/types.h>

/* ************************************************************************

   utilities for creation of shared memory on GPUs

   ************************************************************************ */

#ifdef __cplusplus
extern "C" {
#endif

/* allocate size bytes in shared memory with the specified flags and key.
        returns the pointer to the base address and the shmid, id */
void* ipc_alloc_cuda(
    key_t key, size_t size, int flag, int* id, void** shm_addr, int device_id);

/* allocate GPU memory using a pre-allocated handle slot (embedded in ipcsync_t shm).
       Eliminates per-buffer shmget/shmat by writing/reading cudaIpcMemHandle_t
       directly into handle_slot which resides in the existing sync shared memory.
       Returns the GPU device pointer on success, NULL on failure. */
void* ipc_alloc_cuda_from_handle(cudaIpcMemHandle_t* handle_slot,
                                 size_t size,
                                 int flag,
                                 int device_id);

/* close the CUDA IPC memory handle (for reader processes) */
int ipc_disconnect_cuda(void* devPtr);

/* free GPU memory and close handle (for writer process) */
int ipc_dealloc_cuda(void* devPtr, int device_id);

int ipc_zero_buffer_cuda(void* devPtr, size_t nbytes);

int ipc_set_cuda_device(int device_id);
#ifdef __cplusplus
}
#endif

#endif