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

    uint64_t get_buf_bytes();

    ssize_t close_block(uint64_t nbytes);

    size_t read(void* ptr, size_t bytes);

    size_t seek(int64_t offset, int whence);
};

} // namespace jue

#endif