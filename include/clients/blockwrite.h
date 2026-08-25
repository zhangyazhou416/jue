
#ifndef __DataBlockWrite_h
#define __DataBlockWrite_h

#include "clients/datablock.h"

#include <queue>

namespace jue {

class DataBlockWrite : public DataBlock
{
public:
    DataBlockWrite(const char* key);

    ~DataBlockWrite();

    void set_device(int id);

    void open();

    void lock();

    void page();

    void close();

    void unlock();

    void write_header(const char* header);

    ssize_t write_data(void* ptr, size_t bytes);

    void* open_block();

    ssize_t close_block(uint64_t bytes);

    ssize_t update_block(uint64_t bytes);

    void zero_next_block();

private:
    std::queue<void*> opened_blocks;

    int dev_id;

    char* dev_ptr;

    size_t dev_bytes;
};

} // namespace jue

#endif
