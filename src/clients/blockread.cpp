#include "clients/blockread.h"
#include <cstring>
#include <stdexcept>

namespace jue {

DataBlockRead::DataBlockRead(const char* key) : DataBlock(key) { connect(); }

DataBlockRead::~DataBlockRead()
{
    /* Destructors must never propagate exceptions */
    try {
        if (locked)
            unlock();
        if (connected)
            disconnect();
    } catch (const std::exception& e) {
        fprintf(stderr, "jue::DataBlockRead::~DataBlockRead(): %s\n", e.what());
    }
}

void DataBlockRead::lock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockRead::lock() not connected to data block");

    if (locked)
        throw std::runtime_error("jue::DataBlockRead::lock() block already locked");

    if (header_block->lock_read() < 0)
        throw std::runtime_error(
            "jue::DataBlockRead::lock() could not lock header block for reading");

    if (data_block->begin_reading() < 0)
        throw std::runtime_error(
            "jue::DataBlockRead::lock() could not begin reading data block");

    locked = true;
}

void DataBlockRead::unlock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockRead::unlock() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockRead::unlock() block already locked");

    if (header_block->unlock_read() < 0)
        throw std::runtime_error(
            "jue::DataBlockRead::unlock() could not unlock header block from "
            "reading");

    locked = false;
}

void DataBlockRead::close()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockRead::close() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockRead::close() block already locked");

    data_block->reset();

    if (data_block->is_open()) {
        if (data_block->end_reading() < 0)
            throw std::runtime_error(
                "jue::DataBlockRead::close() could not end reading data block");
    }
}

char* DataBlockRead::read_header()
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockRead::read_header() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockRead::read_header() block already locked");

    uint64_t block_id = 0;
    char* header_buf = header_block->get_next_read(&block_id);
    if (!header_buf) {
        if (header_block->was_interrupted()) {
            /* Interrupted (e.g. Ctrl-C) while parked waiting for the
               header: not an error, let the caller exit cleanly. */
            fprintf(stderr, "jue::DataBlockRead::read_header() interrupted\n");
            return nullptr;
        }
        throw std::runtime_error(
            "jue::DataBlockRead::read_header() could not get next header buffer");
    }

    /* The header text should be NUL terminated within the buffer; bound the
       scan so a malformed writer cannot send strlen past the allocation. */
    size_t to_copy = strnlen(header_buf, header_bufsz);
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;

    // make a local copy of the header
    memcpy(header, header_buf, to_copy);

    // ensure terminating null character is written
    char* header_ptr = (char*)header;
    header_ptr[to_copy] = '\0';

    if (header_block->mark_cleared() < 0)
        throw std::runtime_error(
            "jue::DataBlockRead::read_header() could not mark header buffer "
            "cleared");

    return header_ptr;
}

void* DataBlockRead::open_block()
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockRead::open_block() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockRead::open_block() block already locked");

    // check for EOD prior to opening a new block
    if (data_block->eod()) {
        curr_buf_bytes = 0;
        return NULL;
    }

    curr_buf = (void*)data_block->open_block_read(&curr_buf_bytes, &curr_buf_id);
    if (!curr_buf) {
        if (data_block->was_interrupted()) {
            /* Interrupted (e.g. Ctrl-C) while parked waiting for data:
               not an error, let the caller's loop exit cleanly. */
            fprintf(stderr, "jue::DataBlockRead::open_block() interrupted\n");
            return NULL;
        }
        if (data_block->eod()) {
            /* EOD landed between the pre-check and the open: the ring-level
               guard stopped us cleanly — same contract as the eod() check
               above. */
            curr_buf_bytes = 0;
            return NULL;
        }
        throw std::runtime_error(
            "jue::DataBlockRead::open_block() failed to open block for reading");
    }

    return curr_buf;
}

bool DataBlockRead::get_block_meta(uint64_t* seq, uint64_t* user0, uint64_t* user1, uint32_t* flags) const
{
    const ipcbufmeta_t* m = data_block->get_block_meta();
    if (!m)
        return false;
    if (seq)
        *seq = m->seq;
    if (user0)
        *user0 = m->user[0];
    if (user1)
        *user1 = m->user[1];
    if (flags)
        *flags = m->flags;
    return true;
}

bool DataBlockRead::was_dropped() const { return data_block->was_dropped(); }

uint64_t DataBlockRead::lag_blocks() const
{
    int iread = data_block->get_iread();
    return iread >= 0 ? data_block->lag_blocks(iread) : 0;
}

uint64_t DataBlockRead::get_buf_bytes() { return curr_buf_bytes; }

ssize_t DataBlockRead::close_block(uint64_t nbytes)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockRead::close_block() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockRead::close_block() not locked as reader");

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
    if (nread < 0)
        throw std::runtime_error("jue::DataBlockRead::read() ipcio_read error");

    return (size_t)nread;
}

size_t DataBlockRead::seek(int64_t offset, int whence)
{
    return (size_t)data_block->seek(offset, whence);
}

} // namespace jue
