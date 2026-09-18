#ifndef __DATABLOCK_H
#define __DATABLOCK_H

#include "clients/asciiheader.h"
#include "smbuf/ipcbuf.hpp"
#include "smbuf/ipcio.hpp"
#include <cstdio>
#include <cstdlib>
#include <memory>

namespace jue {

/* DataBlock - a header ring (key+1) + data ring (key) pair with a single
   role on top: DataBlockWrite / DataBlockRead / DataBlockView.

   Contract:
     - One object per thread; not thread-safe.
     - Errors throw std::runtime_error. Destructors never throw: they
       attempt unlock()/disconnect() and swallow+log any failure.
     - disconnect() is idempotent (no-op if not connected).
     - Blocking waits are interruptible: set_interrupt() + the interrupt
       flag make open_block()/read_header() fail with was_interrupted()
       true — distinguishable from EOD or error. */
class DataBlock
{
public:
    DataBlock(const char* key);

    virtual ~DataBlock();

    void connect();

    void connect(int timeout);

    void disconnect();

    virtual void lock() = 0;

    virtual void unlock() = 0;

    virtual void close() = 0;

    virtual void* open_block() = 0;

    virtual int64_t close_block(uint64_t bytes) = 0;

    uint64_t get_data_bufsz() { return data_bufsz; }

    uint64_t get_data_nbufs() { return data_nbufs; }

    uint64_t get_header_bufsz() { return header_bufsz; }

    uint64_t get_header_nbufs() { return header_nbufs; }

    inline bool is_block_open() { return block_open; }

    inline bool is_block_full() { return (curr_buf_bytes == data_bufsz); }

    uint64_t get_buf_id() { return curr_buf_id; }

    const char* get_header() { return reinterpret_cast<const char*>(header); }

    char** get_header_addresses() { return header_addresses; }

    char** get_data_addresses() { return data_addresses; }

    int get_device() { return device_id; }

    void register_cuda();

    void unregister_cuda();

    /*! Register an async-signal-safe stop flag (set e.g. by a SIGINT
        handler). Blocking on open_block() then aborts within ~200 ms
        instead of parking until data flows. Applies to both the data
        and header blocks. */
    void set_interrupt(volatile int* flag)
    {
        if (data_block)
            data_block->set_interrupt(flag);
        if (header_block)
            header_block->set_interrupt(flag);
    }

    /*! True when the most recent blocking call returned early because the
        registered interrupt flag was raised — as opposed to end-of-data
        or a hard error. Check after open_block() / read_header() return
        nullptr. */
    bool was_interrupted() const
    {
        return (data_block && data_block->was_interrupted()) ||
               (header_block && header_block->was_interrupted());
    }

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