#ifndef __DataBlockRead_h
#define __DataBlockRead_h

#include "clients/datablock.h"

namespace jue {

class DataBlockRead : public DataBlock
{

public:
    DataBlockRead(const char* key);

    ~DataBlockRead();

    void lock();

    void unlock();

    char* read_header();

    void close();

    void* open_block();

    /*! Metadata of the current block (valid after open_block()).
        Returns false when no block has been handed over yet. */
    bool get_block_meta(uint64_t* seq, uint64_t* user0, uint64_t* user1, uint32_t* flags) const;

    /*! True when the most recent open_block() re-anchored this reader at
        the oldest intact block (the writer lapped it — see
        IpcBuf::set_drop_policy). The skipped blocks are gone. */
    bool was_dropped() const;

    /*! This reader's distance to the writer (w_buf_next - r_buf) */
    uint64_t lag_blocks() const;

    uint64_t get_buf_bytes();

    ssize_t close_block(uint64_t nbytes);

    size_t read(void* ptr, size_t bytes);

    size_t seek(int64_t offset, int whence);
};

} // namespace jue

#endif