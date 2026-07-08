#include "smbuf/ipcutil_cuda.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>

/*!
  Returns a device pointer to a shared memory block and its shmid
*/

void* ipc_alloc_cuda(
    key_t key, size_t size, int flag, int* shmid, void** shm_addr, int device_id)
{
    void* devPtr = 0;

    size_t handle_size = sizeof(cudaIpcMemHandle_t);
    cudaError_t error;

#ifdef _DEBUG
    fprintf(stderr,
            "ipc_alloc_cuda: shmget(key=%x size=%ld, flag=%x)\n",
            key,
            handle_size,
            flag);
#endif

    int id = shmget(key, handle_size, flag);
    if (id < 0) {
        fprintf(stderr,
                "ipc_alloc_cuda: shmget (key=%x, size=%ld, flag=%x) %s\n",
                key,
                handle_size,
                flag,
                strerror(errno));
        return 0;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc_cuda: shmid=%d\n", id);
#endif

    // pointer to cudaIpcMemHandle_t
    *shm_addr = shmat(id, 0, flag);
    if (*shm_addr == (void*)-1) {
        fprintf(stderr,
                "ipc_alloc_cuda: shmat (shmid=%d) %s\n"
                "ipc_alloc_cuda: after shmget (key=%x, size=%ld, flag=%x)\n",
                id,
                strerror(errno),
                key,
                size,
                flag);
        return 0;
    }

    cudaIpcMemHandle_t* handlePtr = (cudaIpcMemHandle_t*)*shm_addr;

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc_cuda: shm_addr=%p handlePtr=%p\n", *shm_addr, handlePtr);
    fprintf(stderr, "ipc_alloc_cuda: selecting device %d\n", device_id);
#endif

    error = cudaSetDevice(device_id);
    if (error != cudaSuccess) {
        fprintf(stderr,
                "failed to select cuda device %d: %s\n",
                device_id,
                cudaGetErrorString(error));
        return 0;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc_cuda: selected device %d\n", device_id);
#endif

    // if we are wanting to create a shared memory segment of size bytes
    if (flag & IPC_CREAT) {
        // allocate device memory
#ifdef _DEBUG
        fprintf(
            stderr, "ipc_alloc_cuda: allocating device memory of size %ld bytes\n", size);
#endif
        error = cudaMalloc(&devPtr, size);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "failed to allocate %ld bytes on device %d: %s\n",
                    size,
                    device_id,
                    cudaGetErrorString(error));
            return 0;
        }
#ifdef _DEBUG
        fprintf(
            stderr, "ipc_alloc_cuda: cudaIpcGetMemHandle (%p, %p)\n", handlePtr, devPtr);
#endif

        // get an event handle associated with that memory, writing to handlePtr
        error = cudaIpcGetMemHandle(handlePtr, devPtr);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "failed to get IPC memory handle for devPtr=%p on device %d: %s\n",
                    devPtr,
                    device_id,
                    cudaGetErrorString(error));
            return 0;
        }
    } else {
#ifdef _DEBUG
        fprintf(stderr, "ipc_alloc_cuda: cudaIpcOpenMemHandle()\n");
#endif
        // get a pointer to existing device memory using handlePtr
        error = cudaIpcOpenMemHandle(&devPtr, *handlePtr, cudaIpcMemLazyEnablePeerAccess);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "ipc_alloc_cuda: failed to open memory handle to segment: %s\n",
                    cudaGetErrorString(error));
            return 0;
        }
    }
#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc_cuda: devPtr=%p\n", devPtr);
#endif

    if (shmid) {
        *shmid = id;
    }

    return devPtr;
}

/*!
  Returns a device pointer using a pre-allocated cudaIpcMemHandle_t slot.

  When creating (IPC_CREAT in flag):
    - Allocates GPU memory via cudaMalloc
    - Exports the handle via cudaIpcGetMemHandle → writes to *handle_slot

  When connecting (no IPC_CREAT):
    - Reads the handle from *handle_slot
    - Imports via cudaIpcOpenMemHandle → returns a device pointer

  The handle_slot must reside in shared memory visible to both
  the writer and reader processes.
*/
void* ipc_alloc_cuda_from_handle(cudaIpcMemHandle_t* handle_slot,
                                 size_t size,
                                 int flag,
                                 int device_id)
{
    void* devPtr = 0;
    cudaError_t error;

#ifdef _DEBUG
    fprintf(stderr,
            "ipc_alloc_cuda_from_handle: handle_slot=%p size=%ld flag=%x dev=%d\n",
            (void*)handle_slot,
            size,
            flag,
            device_id);
#endif

    error = cudaSetDevice(device_id);
    if (error != cudaSuccess) {
        fprintf(stderr,
                "ipc_alloc_cuda_from_handle: failed to select cuda device %d: %s\n",
                device_id,
                cudaGetErrorString(error));
        return 0;
    }

    // If we are creating the shared memory segment
    if (flag & IPC_CREAT) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipc_alloc_cuda_from_handle: allocating device memory %ld bytes\n",
                size);
#endif
        error = cudaMalloc(&devPtr, size);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "ipc_alloc_cuda_from_handle: failed to allocate %ld bytes on device "
                    "%d: %s\n",
                    size,
                    device_id,
                    cudaGetErrorString(error));
            return 0;
        }

#ifdef _DEBUG
        fprintf(stderr,
                "ipc_alloc_cuda_from_handle: cudaIpcGetMemHandle (%p, %p)\n",
                (void*)handle_slot,
                (void*)devPtr);
#endif
        error = cudaIpcGetMemHandle(handle_slot, devPtr);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "ipc_alloc_cuda_from_handle: failed to get IPC memory handle: %s\n",
                    cudaGetErrorString(error));
            return 0;
        }
    } else {
#ifdef _DEBUG
        fprintf(stderr, "ipc_alloc_cuda_from_handle: cudaIpcOpenMemHandle()\n");
#endif
        error =
            cudaIpcOpenMemHandle(&devPtr, *handle_slot, cudaIpcMemLazyEnablePeerAccess);
        if (error != cudaSuccess) {
            fprintf(stderr,
                    "ipc_alloc_cuda_from_handle: failed to open memory handle: %s\n",
                    cudaGetErrorString(error));
            return 0;
        }
    }

#ifdef _DEBUG
    fprintf(stderr, "ipc_alloc_cuda_from_handle: devPtr=%p\n", (void*)devPtr);
#endif

    return devPtr;
}

// detach form memory segment
int ipc_disconnect_cuda(void* devPtr)
{
#ifdef _DEBUG
    fprintf(stderr, "ipc_disconnect_cuda: ipc_disconnect_cuda(%p)\n", devPtr);
#endif

    cudaError_t error = cudaIpcCloseMemHandle(devPtr);
    if (error != cudaSuccess) {
        fprintf(stderr,
                "ipc_disconnect_cuda: failed to close memory handle to segment: %s\n",
                cudaGetErrorString(error));
        return -1;
    }
    return 0;
}

// deallocate memory segment
int ipc_dealloc_cuda(void* devPtr, int device_id)
{
    cudaSetDevice(device_id);
#ifdef _DEBUG
    fprintf(stderr, "ipc_disconnect_cuda: cudaFree(%p)\n", devPtr);
#endif
    cudaError_t error = cudaFree(devPtr);
    if (error != cudaSuccess) {
        fprintf(stderr,
                "ipc_disconnect_cuda: failed to free device memory: %s\n",
                cudaGetErrorString(error));
        return -1;
    }

    return 0;
}

int ipc_zero_buffer_cuda(void* devPtr, size_t nbytes)
{
    cudaError_t error = cudaMemset(devPtr, 0, nbytes);
    if (error != cudaSuccess) {
        fprintf(stderr,
                "ipc_zero_buffer_cuda: failed to zero device memory: %s\n",
                cudaGetErrorString(error));
        return -1;
    }

    return 0;
}

int ipc_set_cuda_device(int device_id)
{
    cudaError_t err;
    if (device_id >= 0) {
#ifdef _DEBUG
        fprintf(stderr, "ipc_set_cuda_device: cudaSetDevice(%d)\n", device_id);
#endif
        err = cudaSetDevice(device_id);
        if (err != cudaSuccess) {
            fprintf(stderr,
                    "ipc_set_cuda_device: cudaSetDevice failed %s\n",
                    cudaGetErrorString(err));
            return -1;
        }
    } else {
#ifdef _DEBUG
        fprintf(stderr, "ipc_set_cuda_device: device_id=%d\n", device_id);
#endif
    }
    return 0;
}