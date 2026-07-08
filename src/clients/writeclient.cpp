#include "clients/writeclient.h"
#include "smbuf/ipcio.hpp"
#include <cstring>

jue::WriteClient::WriteClient(const char* key) : jue::Client(key)
{
    connect();
    lock();

    buffer = NULL;
    block_size = 0;
    bytes_transferred_loop = 0;
}

jue::WriteClient::~WriteClient()
{
    unlock();
    disconnect();
}

void jue::WriteClient::lock()
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::lock() not connected to data block\n");
        exit(-1);
    }

    if (locked) {
        fprintf(stderr, "jue::WriteClient::lock() block already locked\n");
        exit(-1);
    }

    if (header_block->lock_write() < 0) {
        fprintf(stderr,
                "jue::WriteClient::lock() could not lock header block for writing\n");
        exit(-1);
    }

    if (data_block->begin_writing() < 0) {
        fprintf(stderr, "jue::WriteClient::lock() could not begin writing data block\n");
        exit(-1);
    }

    locked = true;
}

void jue::WriteClient::unlock()
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::unlock() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::WriteClient::unlock() block not locked\n");
        exit(-1);
    }

    if (header_block->unlock_write() < 0) {
        fprintf(
            stderr,
            "jue::WriteClient::unlock() could not unlock header block from writing\n");
        exit(-1);
    }

    locked = false;
}

void jue::WriteClient::close()
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::close() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::WriteClient::close() block not locked\n");
        exit(-1);
    }

    if (data_block->is_open()) {
        if (data_block->end_writing() < 0) {
            fprintf(stderr,
                    "jue::WriteClient::close() could not end writing data block\n");
            exit(-1);
        }
    }
}

int jue::WriteClient::write_header()
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::write_header() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::WriteClient::write_header() block not locked\n");
        exit(-1);
    }

    // Get the next empty header buffer
    char* header_buf = header_block->get_next_write();
    if (!header_buf) {
        fprintf(stderr,
                "jue::WriteClient::write_header() could not get next header buffer\n");
        return -1;
    }

    // Copy the ASCII header into the shared memory buffer
    const char* hdr_str = asciiheader.raw();
    size_t to_copy = strlen(hdr_str);
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;
    memcpy(header_buf, hdr_str, to_copy);
    header_buf[to_copy] = '\0';

    // Mark the header buffer as filled for readers
    if (header_block->mark_filled(header_bufsz) < 0) {
        fprintf(stderr,
                "jue::WriteClient::write_header() could not mark header buffer filled\n");
        return -1;
    }

    // Store a local copy for reference
    header_size = asciiheader.get_header_size();
    if (header) {
        memcpy(header, header_buf, header_size);
    }

    return 0;
}

void* jue::WriteClient::open_block()
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::open_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::WriteClient::open_block() block not locked\n");
        exit(-1);
    }

    uint64_t curr_buf_id_local = 0;
    curr_buf = (void*)data_block->open_block_write(&curr_buf_id_local);
    if (!curr_buf) {
        fprintf(stderr,
                "jue::WriteClient::open_block() failed to open block for writing\n");
        return NULL;
    }

    curr_buf_id = curr_buf_id_local;
    curr_buf_bytes = data_block->get_bufsz();
    block_open = true;

    return curr_buf;
}

uint64_t jue::WriteClient::get_buf_bytes() { return curr_buf_bytes; }

int64_t jue::WriteClient::close_block(uint64_t bytes)
{
    if (!connected) {
        fprintf(stderr, "jue::WriteClient::close_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::WriteClient::close_block() block not locked\n");
        exit(-1);
    }

    curr_buf = 0;
    curr_buf_bytes = 0;
    block_open = false;
    return data_block->close_block_write(bytes);
}

int64_t jue::WriteClient::write(void* ptr, uint64_t bytes)
{
    if (data_block->eod()) {
        fprintf(stderr, "jue::WriteClient::write() EOD on data block\n");
        exit(-1);
    }

    int64_t bytes_written = data_block->write((char*)ptr, bytes);
    if (bytes_written < 0) {
        fprintf(stderr, "jue::WriteClient::write() ipcio_write error\n");
        exit(-1);
    }

    return bytes_written;
}

int64_t jue::WriteClient::seek(int64_t offset, int whence)
{
    return data_block->seek(offset, whence);
}

void jue::WriteClient::configure() { block_size = get_data_bufsz(); }

int64_t jue::WriteClient::main()
{
    // Write the ASCII header to the header block
    write_header();

    // Client's open function to set up the data source
    open_client();

    // Perform the data transfer
    io_loop();

    // Call client's close method at the end of data
    close_client();

    // Close the data block (signals EOD to readers)
    close();

    return bytes_transferred_loop;
}

int64_t jue::WriteClient::io_loop()
{
    int64_t bytes_remaining, bytes_to_transfer, bytes_written;
    bytes_to_transfer = 0;

    while (transfer_bytes == -1 || bytes_transferred_loop < transfer_bytes) {
        // Determine how many bytes to transfer on this iteration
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

        // Open a new block for writing
        buffer = open_block();
        if (!buffer) {
            fprintf(stderr, "jue::WriteClient::io_loop() failed to open write block\n");
            exit(-1);
        }

        // Let the subclass fill the buffer
        bytes_written = io_block(buffer, static_cast<uint64_t>(bytes_to_transfer));
        if (bytes_written < 0) {
            fprintf(stderr, "jue::WriteClient::io_loop() io_block failed\n");
            exit(-1);
        }

        // Close the block, marking it filled
        close_block(static_cast<uint64_t>(bytes_written));

        bytes_transferred_loop += bytes_written;

        // If this is the last transfer, signal end of data
        if (transfer_bytes != -1 && bytes_transferred_loop >= transfer_bytes) {
            break;
        }

        // If the subclass wrote fewer bytes than requested, assume done
        if (bytes_written < bytes_to_transfer) {
            break;
        }
    }

    return bytes_transferred_loop;
}
