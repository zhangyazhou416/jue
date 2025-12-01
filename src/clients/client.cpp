#include "clients/client.h"
#include <unistd.h>
#include <cstdlib>
#include <stdexcept>

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif

jue::Client::Client(const char* _key)
{
    key_t key;

    // parse key into a dada key
    if (sscanf(_key, "%x", &key) != 1) {
        fprintf(stderr, "jue::Client::Client could not parse %s as psrdada key\n", _key);
        throw std::runtime_error("Bad psrdada key");
    }

    // keys for the header + data unit
    data_block_key = key;
    header_block_key = key + 1;

    ipcbuf_t ipcbuf_init = IPCBUF_INIT;
    ipcio_t ipcio_init = IPCIO_INIT;

    header_block = (ipcbuf_t*)malloc(sizeof(ipcbuf_t));
    *header_block = ipcbuf_init;

    data_block = (ipcio_t*)malloc(sizeof(ipcio_t));
    *data_block = ipcio_init;

    connected = false;
    locked = false;
    block_open = false;
    curr_buf = 0;
    curr_buf_bytes = 0;
    curr_buf_id = 0;
    header = 0;
    header_bufsz = 0;
    header_nbufs = 0;
    header_addresses = NULL;
    data_bufsz = 0;
    data_nbufs = 0;
    data_addresses = NULL;

    device_id = -1;

    buffer = NULL;
}

jue::Client::~Client()
{
    if (header_block)
        free(header_block);
    if (data_block)
        free(data_block);
}

void jue::Client::connect() { return connect(0); }

void jue::Client::connect(int timeout)
{
    if (connected) {
        fprintf(stderr, "jue::Client::connect already connected to data block\n");
    }

    int conn_attempts = 0;

    while (!connected) {
        try {
            if (ipcbuf_connect(header_block, header_block_key) < 0) {
                fprintf(stderr, "jue::Client::connect failed to connect to header block\n");
            }
            if (ipcio_connect(data_block, data_block_key) < 0) {
                fprintf(stderr, "jue::Client::connect failed to connect to data block\n");
            }

            header_bufsz = ipcbuf_get_bufsz(header_block);
            header_nbufs = ipcbuf_get_nbufs(header_block);
            data_bufsz = ipcbuf_get_bufsz((ipcbuf_t*)data_block);
            data_nbufs = ipcbuf_get_nbufs((ipcbuf_t*)data_block);

            header_addresses = ((ipcbuf_t*)header_block)->buffer;
            data_addresses = ((ipcbuf_t*)data_block)->buffer;

            header = (char*)malloc(header_bufsz);

#ifdef HAVE_CUDA
            device_id = ipcbuf_get_device((ipcbuf_t*)data_block);
#endif

            connected = true;
        } catch (const char* msg) {
            if (conn_attempts < timeout) {
                sleep(1);
                conn_attempts++;
            } else {
                fprintf(stderr, "jue::Client::connect could not connect to data block after %d attempts\n",
                           timeout);
            }
        }
    }
}

void jue::Client::disconnect()
{
    if (!connected) {
        fprintf(stderr, "jue::Client::disconnect not connected to data block\n");
        exit(-1);
    }
    if (ipcio_disconnect(data_block) < 0) {
        fprintf(stderr, 
            "jue::Client::disconnect failed to disconnect from data block\n");
        exit(-1);
    }
    if (ipcbuf_disconnect(header_block) < 0) {
        fprintf(stderr, 
            "jue::Client::disconnect failed to disconnect from header block\n");
        exit(-1);
    }

    connected = false;
    locked = false;
    block_open = false;
    header_bufsz = 0;
    header_nbufs = 0;
    header_addresses = NULL;
    data_bufsz = 0;
    data_nbufs = 0;
    data_addresses = NULL;
    curr_buf = 0;
    curr_buf_bytes = 0;
    curr_buf_id = 0;
    if (header)
        free(header);
    header = 0;
}

void jue::Client::register_cuda()
{
#ifdef HAVE_CUDA
    // don't register data blocks that reside on device.
    if (device_id < 0) {
        fprintf(stderr, "jue::Client::register_cuda cannot register data block that "
                   "resides on "
                   "the device\n");
        return;
    }

    ipcbuf_t* db = (ipcbuf_t*)data_block;

    // ensure that the data blocks are SHM locked
    if (ipcbuf_lock(db) < 0)
        throw std::runtime_error("failed to lock buffers into RAM");

    unsigned int flags = 0;
    cudaError_t rval;
    size_t bufsz = db->sync->bufsz;

    // lock each data block buffer as cuda memory
    for (uint64_t ibuf = 0; ibuf < data_nbufs; ibuf++) {
        rval = cudaHostRegister((void*)db->buffer[ibuf], bufsz, flags);
        if (rval != cudaSuccess)
            throw std::runtime_error("cudaHostRegister failed");
    }
#endif
}

void jue::Client::unregister_cuda()
{
#ifdef HAVE_CUDA
    // don't register data blocks that reside on device.
    if (device_id < 0) {
        fprintf(stderr, "jue::Client::unregister_cuda cannot unregister data block "
                   "that resides "
                   "on the device\n");
        return;
    }

    ipcbuf_t* db = (ipcbuf_t*)data_block;
    cudaError_t rval;

    // lock each data block buffer as cuda memory
    for (uint64_t ibuf = 0; ibuf < data_nbufs; ibuf++) {
        rval = cudaHostUnregister((void*)db->buffer[ibuf]);
        if (rval != cudaSuccess)
            throw std::runtime_error("cudaHostUnRegister failed");
    }
#endif
}