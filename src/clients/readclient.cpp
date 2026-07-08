#include "clients/readclient.h"
#include "smbuf/ipcio.hpp"
#include <cstring>

jue::ReadClient::ReadClient(const char* key) : jue::Client(key)
{
    connect();
    lock();

    buffer = NULL;
    buffer_size = 0;
    block_size = 0;
    bytes_transferred_loop = 0;
}

jue::ReadClient::~ReadClient()
{
    unlock();
    disconnect();
}

void jue::ReadClient::lock()
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::lock() not connected to data block\n");
        exit(-1);
    }

    if (locked) {
        fprintf(stderr, "jue::ReadClient::lock() block already locked\n");
        exit(-1);
    }

    if (header_block->lock_read() < 0) {
        fprintf(stderr,
                "jue::ReadClient::lock() could not lock header block for reading\n");
        exit(-1);
    }

    if (data_block->begin_reading() < 0) {
        fprintf(stderr, "jue::ReadClient::lock() could not begin reading data block\n");
        exit(-1);
    }

    locked = true;
}

void jue::ReadClient::unlock()
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::unlock() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::ReadClient::unlock() block not locked\n");
        exit(-1);
    }

    if (header_block->unlock_read() < 0) {
        fprintf(stderr,
                "jue::ReadClient::unlock() could not unlock header block from reading\n");
        exit(-1);
    }

    locked = false;
}

void jue::ReadClient::close()
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::close() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::ReadClient::close() block not locked\n");
        exit(-1);
    }

    data_block->reset();

    if (data_block->is_open()) {
        if (data_block->end_reading() < 0) {
            fprintf(stderr,
                    "jue::ReadClient::close() could not end reading data block\n");
            exit(-1);
        }
    }
}

char* jue::ReadClient::read_header()
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::read_header() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::ReadClient::read_header() block already locked\n");
        exit(-1);
    }

    uint64_t block_id = 0;
    char* header_buf = header_block->get_next_read(&block_id);
    if (!header_buf) {
        fprintf(stderr,
                "jue::ReadClient::read_header() could not get next header buffer\n");
        exit(-1);
    }

    size_t to_copy = strlen((const char*)header_buf);
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;

    memcpy(header, header_buf, to_copy);

    char* header_ptr = (char*)header;
    header_ptr[to_copy] = '\0';

    if (header_block->mark_cleared() < 0) {
        fprintf(stderr,
                "jue::ReadClient:read_header() could not mark header buffer cleared\n");
        exit(-1);
    }

    return header_ptr;
}

void* jue::ReadClient::open_block()
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::open_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::ReadClient::open_block() block not locked\n");
        exit(-1);
    }

    // check for EOD prior to opening a new block
    if (data_block->eod()) {
        curr_buf_bytes = 0;
        return NULL;
    }

    curr_buf = (void*)data_block->open_block_read(&curr_buf_bytes, &curr_buf_id);
    if (!curr_buf) {
        fprintf(stderr,
                "jue::ReadClient::open_block() failed to open block for reading\n");
        exit(-1);
    }

    return curr_buf;
}

uint64_t jue::ReadClient::get_buf_bytes() { return curr_buf_bytes; }

int64_t jue::ReadClient::close_block(uint64_t bytes)
{
    if (!connected) {
        fprintf(stderr, "jue::ReadClient::open() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::ReadClient::open() block not locked\n");
        exit(-1);
    }

    curr_buf = 0;
    curr_buf_bytes = 0;
    return data_block->close_block_read(bytes);
}

int64_t jue::ReadClient::read(void* ptr, uint64_t bytes)
{
    size_t bytes_read = 0;
    if (data_block->eod()) {
        fprintf(stderr, "jue::ReadClient::read() EOD on data block\n");
        exit(-1);
    }

    // read the specified number of bytes from the data block into the ptr
    bytes_read = data_block->read((char*)ptr, bytes);
    if (bytes_read < 0) {
        fprintf(stderr, "jue::ReadClient::read() ipcio_read error\n");
        exit(-1);
    }

    return bytes_read;
}

int64_t jue::ReadClient::seek(int64_t offset, int whence)
{
    return data_block->seek(offset, whence);
}

void jue::ReadClient::configure() { block_size = get_data_bufsz(); }

int64_t jue::ReadClient::main()
{
    // read the header from the data block, configuring AsciiHeader
    asciiheader.load_from_str(read_header());

    // client's open function to inspect the AsciiHeader
    open_client();

    // perform the data transfer
    io_loop();

    // call clients close method at the end of data
    close_client();

    // close the data block
    close();

    // return the total number of bytes read
    return bytes_transferred_loop;
}

// transfer data to the data block until end condition is meet
int64_t jue::ReadClient::io_loop()
{
    int64_t bytes_remaining, bytes_to_transfer, bytes_read;
    bytes_to_transfer = 0;
    bool eod = false;
    uint64_t buf_bytes;

    while (!eod && (transfer_bytes == -1 || bytes_transferred_loop < transfer_bytes)) {
        // determine how many bytes to transfer on this io_loop
        if (transfer_bytes == -1) {
            bytes_to_transfer = block_size;
        } else {
            bytes_remaining = transfer_bytes - bytes_transferred_loop;
            if (int64_t(block_size) > bytes_remaining) {
                bytes_to_transfer = bytes_remaining;
            } else {
                bytes_to_transfer = int64_t(block_size);
            }
        }

        // open blocks from the read and write DBs
        buffer = open_block();

        // read the number of bytes in the DB
        buf_bytes = get_buf_bytes();

        // check for end of data
        if (buffer == NULL || buf_bytes == 0) {
            eod = true;
        } else {
            bytes_read = io_block(buffer, buf_bytes);
            if (bytes_read != int64_t(buf_bytes)) {
                fprintf(
                    stderr,
                    "jue::ReadClient::io_loop() io_data processed fewer bytes %ld than "
                    "requested %ld\n",
                    bytes_read,
                    buf_bytes);
                exit(-1);
            }

            // update the number of bytes read
            bytes_transferred_loop += bytes_read;
        }

        close_block(buf_bytes);
    }

    return bytes_transferred_loop;
}
