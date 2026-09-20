#include "clients/datablock.h"
#include <unistd.h>
#include <cstdlib>
#include <stdexcept>

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif

jue::DataBlock::DataBlock(const char* _key)
{
    key_t key;

    // parse key into a dada key
    if (sscanf(_key, "%x", &key) != 1) {
        fprintf(stderr, "jue::DataBlock::DataBlock could not parse %s as psrdada key\n", _key);
        throw std::runtime_error("Bad psrdada key");
    }

    // keys for the header + data unit
    data_block_key = key;
    header_block_key = key + 1;

    header_block = std::make_unique<IpcBuf>();
    data_block = std::make_unique<IpcIO>();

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

jue::DataBlock::~DataBlock()
{
    // unique_ptr handles cleanup automatically
}

void jue::DataBlock::connect() { return connect(0); }

void jue::DataBlock::connect(int timeout)
{
    if (connected) {
        fprintf(stderr, "jue::DataBlock::connect already connected to data block\n");
        return;
    }

    int conn_attempts = 0;

    while (!connected) {
        try {
            // IpcBuf::connect returns -1 on failure (it never throws).
            // Bail out instead of dereferencing a half-initialised block.
            if (header_block->connect(header_block_key) < 0)
                throw std::runtime_error("could not connect to header block");
            if (data_block->connect(data_block_key) < 0) {
                header_block->disconnect();
                throw std::runtime_error("could not connect to data block");
            }

            header_bufsz = header_block->get_bufsz();
            header_nbufs = header_block->get_nbufs();
            data_bufsz = data_block->get_bufsz();
            data_nbufs = data_block->get_nbufs();

            header_addresses = header_block->get_buffer_ptrs();
            data_addresses = data_block->get_buffer_ptrs();

            /* calloc: the Python `header` property exposes this buffer
               before the first read_header() fills it — never leak shm
               garbage into a script. */
            header = (char*)calloc(1, header_bufsz);
            if (!header)
                throw std::runtime_error("could not allocate header buffer");

#ifdef HAVE_CUDA
            device_id = data_block->get_device_id();
#endif

            connected = true;
        } catch (...) {
            // Leave the block in a clean state before retrying or giving up.
            header_block->disconnect();
            data_block->disconnect();
            if (conn_attempts < timeout) {
                sleep(1);
                conn_attempts++;
            } else {
                throw;
            }
        }
    }
}

void jue::DataBlock::disconnect()
{
    /* Called from destructors after unlock(): a disconnect of an already
       disconnected block is a no-op, and a failing sub-block disconnect is
       reported but does not abort teardown (nor throw — the remaining
       resources are released regardless). */
    if (!connected) {
        return;
    }

    bool failed = false;

    if (data_block->disconnect() < 0) {
        fprintf(stderr, "jue::DataBlock::disconnect failed to disconnect from data block\n");
        failed = true;
    }
    if (header_block->disconnect() < 0) {
        fprintf(stderr,
                "jue::DataBlock::disconnect failed to disconnect from header block\n");
        failed = true;
    }

    /* Reset local state and release resources even when a sub-block failed
       to disconnect: the next connect() re-initialises everything. */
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

    if (failed) {
        throw std::runtime_error("jue::DataBlock::disconnect failed");
    }
}

void jue::DataBlock::register_cuda()
{
#ifdef HAVE_CUDA
    // don't register data blocks that reside on device.
    if (device_id >= 0) {
        fprintf(stderr,
                "jue::DataBlock::register_cuda cannot register data block that "
                "resides on the device\n");
        return;
    }

    IpcBuf* db = data_block.get();

    // ensure that the data blocks are SHM locked
    if (db->lock_buffers() < 0)
        throw std::runtime_error("failed to lock buffers into RAM");

    unsigned int flags = 0;
    cudaError_t rval;
    size_t bufsz = db->get_bufsz();

    // lock each data block buffer as cuda memory
    for (uint64_t ibuf = 0; ibuf < data_nbufs; ibuf++) {
        rval = cudaHostRegister((void*)db->get_buffer_ptr(ibuf), bufsz, flags);
        if (rval != cudaSuccess)
            throw std::runtime_error("cudaHostRegister failed");
    }
#endif
}

void jue::DataBlock::unregister_cuda()
{
#ifdef HAVE_CUDA
    // don't unregister data blocks that reside on device.
    if (device_id >= 0) {
        fprintf(stderr,
                "jue::DataBlock::unregister_cuda cannot unregister data block "
                "that resides on the device\n");
        return;
    }

    IpcBuf* db = data_block.get();
    cudaError_t rval;

    // lock each data block buffer as cuda memory
    for (uint64_t ibuf = 0; ibuf < data_nbufs; ibuf++) {
        rval = cudaHostUnregister((void*)db->get_buffer_ptr(ibuf));
        if (rval != cudaSuccess)
            throw std::runtime_error("cudaHostUnRegister failed");
    }
#endif
}
