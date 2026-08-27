#include "clients/blockread.h"
#include <cstring>

namespace jue {

DataBlockRead::DataBlockRead(const char* key) : DataBlock(key) { connect(); }

DataBlockRead::~DataBlockRead()
{
    if (locked)
        unlock();
    if (connected)
        disconnect();
}

void DataBlockRead::lock()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockRead::lock() not connected to data block\n");
        exit(-1);
    }

    if (locked) {
        fprintf(stderr, "jue::DataBlockRead::lock() block already locked\n");
        exit(-1);
    }

    if (header_block->lock_read() < 0) {
        fprintf(stderr,
                "jue::DataBlockRead::lock() could not lock header block for reading\n");
        exit(-1);
    }

    if (data_block->begin_reading() < 0) {
        fprintf(stderr,
                "jue::DataBlockRead::lock() could not begin reading data block\n");
        exit(-1);
    }

    locked = true;
}

void DataBlockRead::unlock()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockRead::unlock() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockRead::unlock() block already locked\n");
        exit(-1);
    }

    if (header_block->unlock_read() < 0) {
        fprintf(stderr,
                "jue::DataBlockRead::unlock() could not unlock header block from "
                "reading\n");
        exit(-1);
    }

    locked = false;
}

void DataBlockRead::close()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockRead::close() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockRead::close() block already locked\n");
        exit(-1);
    }

    data_block->reset();

    if (data_block->is_open()) {
        if (data_block->end_reading() < 0) {
            fprintf(stderr,
                    "jue::DataBlockRead::close() could not end reading data block\n");
            exit(-1);
        }
    }
}

char* DataBlockRead::read_header()
{
    if (!connected) {
        fprintf(stderr,
                "jue::DataBlockRead::read_header() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockRead::read_header() block already locked\n");
        exit(-1);
    }

    uint64_t block_id = 0;
    char* header_buf = header_block->get_next_read(&block_id);
    if (!header_buf) {
        const volatile int* intr = header_block->get_interrupt();
        if (intr && *intr) {
            /* Interrupted (e.g. Ctrl-C) while parked waiting for the
               header: not an error, let the caller exit cleanly. */
            fprintf(stderr, "jue::DataBlockRead::read_header() interrupted\n");
            return nullptr;
        }
        fprintf(stderr,
                "jue::DataBlockRead::read_header() could not get next header buffer\n");
        exit(-1);
    }

    size_t to_copy = strlen((const char*)header_buf);
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;

    // make a local copy of the header
    memcpy(header, header_buf, to_copy);

    // ensure terminating null character is written
    char* header_ptr = (char*)header;
    header_ptr[to_copy] = '\0';

    if (header_block->mark_cleared() < 0) {
        fprintf(stderr,
                "jue::DataBlockRead::read_header() could not mark header buffer "
                "cleared\n");
        exit(-1);
    }

    return header_ptr;
}

void* DataBlockRead::open_block()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockRead::open_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockRead::open_block() block already locked\n");
        exit(-1);
    }

    // check for EOD prior to opening a new block
    if (data_block->eod()) {
        curr_buf_bytes = 0;
        return NULL;
    }

    curr_buf = (void*)data_block->open_block_read(&curr_buf_bytes, &curr_buf_id);
    if (!curr_buf) {
        const volatile int* intr = data_block->get_interrupt();
        if (intr && *intr) {
            /* Interrupted (e.g. Ctrl-C) while parked waiting for data:
               not an error, let the caller's loop exit cleanly. */
            fprintf(stderr, "jue::DataBlockRead::open_block() interrupted\n");
            return NULL;
        }
        fprintf(stderr,
                "jue::DataBlockRead::open_block() failed to open block for reading\n");
        exit(-1);
    }

    return curr_buf;
}

uint64_t DataBlockRead::get_buf_bytes() { return curr_buf_bytes; }

ssize_t DataBlockRead::close_block(uint64_t nbytes)
{
    if (!connected) {
        fprintf(stderr,
                "jue::DataBlockRead::close_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockRead::close_block() not locked as reader\n");
        exit(-1);
    }

    curr_buf = 0;
    curr_buf_bytes = 0;
    return data_block->close_block_read(nbytes);
}

size_t DataBlockRead::read(void* ptr, size_t bytes)
{
    size_t bytes_read = 0;

    // check for EOD prior to reading
    if (data_block->eod()) {
        fprintf(stderr,
                "jue::DataBlockRead::read() EoD true on data block, returning 0\n");
        return bytes_read;
    }

    int64_t nread = data_block->read((char*)ptr, bytes);
    if (nread < 0) {
        fprintf(stderr, "jue::DataBlockRead::read() ipcio_read error\n");
        exit(-1);
    }

    return (size_t)nread;
}

size_t DataBlockRead::seek(int64_t offset, int whence)
{
    return (size_t)data_block->seek(offset, whence);
}

} // namespace jue
