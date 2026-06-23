#ifndef __WRITECLIENT_H
#define __WRITECLIENT_H

#include "clients/client.h"

namespace jue {

/* Single-writer client. Uses the simplified begin_writing/end_writing
   API to hide the IpcBuf state machine transitions. Subclasses override
   open_client / close_client / io_block to define the data pipeline. */
class WriteClient : public Client {

public:
    WriteClient(const char* key);
    ~WriteClient();

    void lock();
    void unlock();
    void close();

    /* Write the ASCII header into the header block and mark it filled. */
    int write_header();

    /* Open a block for writing. Returns pointer to the GPU or host buffer. */
    void* open_block();

    /* Close the current write block with nbytes written. */
    int64_t close_block(uint64_t bytes);

    /* Hook: called once after header is written, before io_loop starts. */
    virtual int64_t open_client() = 0;

    /* Hook: called once after io_loop ends, before closing. */
    virtual int64_t close_client() = 0;

    void configure();

    /* Orchestrate the full write: header → open → loop → close. */
    int64_t main();

    /* The primary data transfer loop. */
    int64_t io_loop();

    /* Write bytes from in_data. Subclasses should implement to provide data. */
    virtual int64_t io_block(void* out_data, uint64_t bytes) = 0;

    uint64_t get_buf_bytes();

    int64_t write(void* ptr, uint64_t bytes);

    int64_t seek(int64_t offset, int whence);

private:
    int64_t  bytes_transferred_loop;
    uint64_t block_size;
};

} // namespace jue

#endif
