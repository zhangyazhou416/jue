#include "clients/blockwrite.h"
#include <cstring>
#include <stdexcept>

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif

namespace jue {

DataBlockWrite::DataBlockWrite(const char* key) : DataBlock(key)
{
    dev_id = -1;
    dev_bytes = 0;
    dev_ptr = NULL;

    connect();
}

DataBlockWrite::~DataBlockWrite()
{
    if (dev_ptr) {
#ifdef HAVE_CUDA
        cudaError_t error_id = cudaFree(dev_ptr);
        if (error_id != cudaSuccess)
            fprintf(stderr,
                    "jue::DataBlockWrite::~DataBlockWrite() could not deallocate "
                    "dev_ptr\n");
#endif
        dev_ptr = NULL;
    }

    /* Destructors must never propagate exceptions */
    try {
        if (locked)
            unlock();
        if (connected)
            disconnect();
    } catch (const std::exception& e) {
        fprintf(stderr, "jue::DataBlockWrite::~DataBlockWrite(): %s\n", e.what());
    }
}

void DataBlockWrite::set_device(int id)
{
#ifdef HAVE_CUDA
    dev_id = id;

    cudaError_t error_id = cudaSetDevice(dev_id);
    if (error_id != cudaSuccess)
        fprintf(stderr, "jue::DataBlockWrite::set_device() could not set cuda device\n");

    dev_bytes = data_bufsz;
    error_id = cudaMalloc(&(dev_ptr), dev_bytes);
    if (error_id != cudaSuccess)
        fprintf(stderr,
                "jue::DataBlockWrite::set_device() could not allocate bytes for "
                "dev_ptr\n");
#else
    (void) id;
    throw std::runtime_error(
        "jue::DataBlockWrite::set_device() not built with CUDA support");
#endif
}

void DataBlockWrite::open()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockWrite::open() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::open() data block not locked for writing");

    if (data_block->open('W') < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::open() could not open data block for writing");
}

void DataBlockWrite::lock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockWrite::lock() not connected to data block");

    if (locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::lock() data block already locked");

    if (header_block->lock_write() < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::lock() could not lock header block for writing");

    locked = true;
}

void DataBlockWrite::page()
{
    if (data_block->page_buffers() < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::page() could not page in data block buffers");
}

void DataBlockWrite::close()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockWrite::close() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::close() not locked for writing on data block");

    if (data_block->is_open()) {
        if (data_block->close() < 0)
            throw std::runtime_error(
                "jue::DataBlockWrite::close() could not close data block");
    }

    /* End the header stream as well. The data ring's EOD cannot wake a
       reader that is parked in read_header: that park sits on the header
       ring's full counter, and once the one header buffer has been
       consumed nothing ever increments it again — a reader connecting
       mid-stream (before its first header) stayed parked forever even
       though the writer had finished cleanly. mark_filled(0) takes the
       end-of-xfer path, which issues exactly that wake ticket (full++)
       to every reader and completes the header transfer, so the late
       reader wakes, reads the header, and sees the stream end. */
    if (header_block->is_writing()) {
        if (header_block->enable_eod() < 0)
            throw std::runtime_error(
                "jue::DataBlockWrite::close() could not raise header end-of-data");
        if (header_block->mark_filled(0) < 0)
            throw std::runtime_error(
                "jue::DataBlockWrite::close() could not mark header end-of-data");
    }
}

void DataBlockWrite::unlock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockWrite::unlock() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::unlock() not locked for writing on data block");

    // if we are unlocking, we must close first
    close();

    if (header_block->unlock_write() < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::unlock() could not unlock header block from "
            "writing");

    locked = false;
}

void DataBlockWrite::write_header(const char* header)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::write_header() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockWrite::write_header() not locked as writer");

    char* header_buf = header_block->get_next_write();
    if (!header_buf)
        throw std::runtime_error(
            "jue::DataBlockWrite::write_header() could not get next header buffer");

    size_t to_copy = strlen(header);
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;

    memcpy(header_buf, header, to_copy);
    header_buf[to_copy] = '\0';

    if (header_block->mark_filled(header_bufsz) < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::write_header() could not mark header buffer "
            "filled");
}

ssize_t DataBlockWrite::write_data(void* ptr, size_t bytes)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::write_data() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockWrite::write_data() not locked as writer");

    ssize_t bytes_written = data_block->write((char*)ptr, bytes);
    if (bytes_written < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::write_data() could not write to data block");

    return bytes_written;
}

void* DataBlockWrite::open_block()
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::open_block() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockWrite::open_block() not locked as writer");

    uint64_t curr_buf_id_local = 0;
    curr_buf = (void*)data_block->open_block_write(&curr_buf_id_local);
    if (!curr_buf) {
        if (!data_block->was_interrupted())
            fprintf(
                stderr,
                "jue::DataBlockWrite::open_block() failed to open block for writing\n");
        /* Interrupted (e.g. Ctrl-C) while parked waiting for a clear:
           not an error — return NULL and let the caller's loop exit. */
        return NULL;
    }

    curr_buf_id = curr_buf_id_local;
    curr_buf_bytes = data_bufsz;
    opened_blocks.push(curr_buf);
    block_open = true;

    return curr_buf;
}

int DataBlockWrite::set_block_meta(uint64_t seq, uint64_t user0, uint64_t user1, uint32_t flags)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::set_block_meta() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::set_block_meta() not locked as writer");

    if (!block_open)
        throw std::runtime_error(
            "jue::DataBlockWrite::set_block_meta() no block is open");
    return data_block->set_block_meta(seq, user0, user1, flags);
}

ssize_t DataBlockWrite::close_block(uint64_t bytes)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::close_block() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::close_block() not locked as writer");

    if (!opened_blocks.empty())
        opened_blocks.pop();

    block_open = (opened_blocks.size() > 0);
    if (block_open)
        curr_buf = opened_blocks.front();
    else
        curr_buf = NULL;

    return data_block->close_block_write(bytes);
}

ssize_t DataBlockWrite::update_block(uint64_t bytes)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::update_block() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::update_block() not locked as writer");

    return data_block->update_block_write(bytes);
}

void DataBlockWrite::zero_next_block()
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockWrite::zero_next_block() not connected to data block");

    if (!locked)
        throw std::runtime_error(
            "jue::DataBlockWrite::zero_next_block() not locked as writer");

    if (data_block->zero_next_block() < 0)
        throw std::runtime_error(
            "jue::DataBlockWrite::zero_next_block() could not zero next block");
}

} // namespace jue
