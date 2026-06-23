#ifndef __READCLIENT_H
#define __READCLIENT_H

#include "clients/client.h"
namespace jue {
class ReadClient : public Client {
public:
    ReadClient(const char* key);

    ~ReadClient();

    void lock();

    void unlock();

    void close();

    char* read_header();

    void* open_block();

    virtual int64_t open_client() = 0;

    virtual int64_t close_client() = 0;

    virtual int64_t process() = 0;

    void configure();

    int64_t main();

    // the primary data transfer loop
    int64_t io_loop();

    // method to transfer input data to output data
    virtual int64_t io_block(void* in_data, uint64_t bytes) = 0;

    uint64_t get_buf_bytes();

    int64_t close_block(uint64_t bytes);

    int64_t read(void* ptr, uint64_t bytes);

    int64_t seek(int64_t offset, int whence);

private:
    int64_t bytes_transferred_loop;

    size_t buffer_size;

    uint64_t block_size;
};
} // namespace jue

#endif