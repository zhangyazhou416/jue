#ifndef __CLIENT_H
#define __CLIENT_H

#include "smbuf/ipcbuf.hpp"
#include "smbuf/ipcio.hpp"
#include "clients/asciiheader.h"
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace jue {

class Client
{
public:
    Client(const char* key);

    virtual ~Client();

    void connect();

    void connect(int timeout);

    void disconnect();

    virtual void lock() = 0;

    virtual void unlock() = 0;

    virtual void close() = 0;

    virtual void* open_block() = 0;

    virtual int64_t close_block(uint64_t bytes) = 0;

    const uint64_t get_data_bufsz() { return data_bufsz; }

    const uint64_t get_data_nbufs() { return data_nbufs; }

    const uint64_t get_header_bufsz() { return header_bufsz; }

    const uint64_t get_header_nbufs() { return header_nbufs; }

    inline const bool is_block_open() { return block_open; }

    inline const bool is_block_full() { return (curr_buf_bytes == data_bufsz); }

    const uint64_t get_buf_id() { return curr_buf_id; }

    const char* get_header() { return reinterpret_cast<const char*>(header); }

    char** get_header_addresses() { return header_addresses; }

    char** get_data_addresses() { return data_addresses; }

    int get_device() { return device_id; }

    void register_cuda();

    void unregister_cuda();

protected:

    std::unique_ptr<IpcBuf> header_block;

    std::unique_ptr<IpcIO> data_block;

    bool connected;

    bool locked;

    bool block_open;

    uint64_t header_bufsz;

    uint64_t header_nbufs;

    uint64_t data_bufsz;

    uint64_t data_nbufs;

    void* curr_buf;

    uint64_t curr_buf_id;

    uint64_t curr_buf_bytes;

    void* header;

    uint64_t header_size;

    int device_id;

    char** header_addresses;

    char** data_addresses;

    // header to be transferred to the target
    AsciiHeader asciiheader;

    // total number of bytes to transfer to/from the target
    int64_t transfer_bytes;

    // the optimal number of bytes to transfer at a time to/from the target
    int64_t optimal_bytes;

    // a temporary buffer to transfer data between target and DB
    void* buffer;

private:
    key_t data_block_key;

    key_t header_block_key;
};

} // namespace jue

#endif