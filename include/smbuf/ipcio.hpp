#ifndef __JUESMBUF_IPCIO_HPP
#define __JUESMBUF_IPCIO_HPP

/* ************************************************************************

   IpcIO - a C++ class for streaming I/O on top of an IpcBuf ring buffer.

   Replaces the C ipcio_t struct and associated free functions.

   Inherits publicly from IpcBuf, preserving the "first member" layout
   for compatibility with code that casts between the two types.

   Concurrency / failure contract:
     - One object per thread. IpcIO is NOT thread-safe; blocking waits are
       interruptible via IpcBuf::set_interrupt() (see ipcbuf.hpp).
     - CUDA transfers fail fast: a failed cudaMemcpyAsync (or its stream
       sync) makes write()/read() return -1 immediately rather than
       silently dropping data.
     - After a failed or interrupted call, check was_interrupted() to
       distinguish an interrupt from a genuine error/EOD.

   ************************************************************************ */

#include "smbuf/ipcbuf.hpp"

#include <stdint.h>
#include <sys/types.h>
#include <vector>

namespace jue {

class IpcIO : public IpcBuf
{
public:
    /* ---- Construction / Destruction ---- */

    IpcIO();
    ~IpcIO() override;

    /* Disallow copy, allow move */
    IpcIO(const IpcIO&) = delete;
    IpcIO& operator=(const IpcIO&) = delete;
    IpcIO(IpcIO&& other) noexcept;
    IpcIO& operator=(IpcIO&& other) noexcept;

    /* ---- Lifetime ---- */

    int create(key_t key,
               uint64_t nbufs,
               uint64_t bufsz,
               unsigned num_read,
               int device_id = -1,
               int shm_flags = 0);
    int connect(key_t key);
    int disconnect();
    int destroy();

    /* ---- Open / Close ----

       Read/write modes:
         'r' = inactive reader: has not yet started reading
         'R' = active reader: is reading
         'w' = inactive writer: has not yet started writing
         'W' = active writer: is writing
    */

    int open(char rdwrt);
    int close(); /* close and unlock */
    int stop();  /* stop writing (no unlock) */
    bool is_open() const;

    /* ---- Simplified single-writer / multi-reader API ----

       These methods encapsulate the state-machine transitions
       (Writer → WChange → Writing and back) into two calls.
       Intended for the common astronomy pipeline pattern:
         writer: begin_writing → write → end_writing
         reader: begin_reading → read → end_reading
    */

    /* Lock as writer, register SOD at the current write position,
       and prepare for streaming writes. Equivalent to:
         open('W') + start(0)  */
    int begin_writing();

    /* Signal EOD (if writing), finalise the current buffer,
       and unlock the writer. Equivalent to:
         stop() + close()  */
    int end_writing();

    /* Lock as reader, wait for SOD, prepare for streaming reads.
       Equivalent to: open('R')  */
    int begin_reading();

    /* Unlock the reader. Equivalent to: close()  */
    int end_reading();

    /* ---- Start of data for writes ---- */

    int start(uint64_t byte);
    uint64_t sod_minimum() const;

    /* ---- Space queries ---- */

    int64_t space_left() const;
    float percent_full() const;

    /* ---- Streaming I/O ---- */

    int64_t write(char* ptr, uint64_t bytes);
    int64_t read(char* ptr, uint64_t bytes);
    int64_t seek(int64_t offset, int whence);
    uint64_t tell() const;

    /* ---- Block I/O (direct buffer access) ---- */

    char* open_block_read(uint64_t* curbufsz, uint64_t* block_id);
    int close_block_read(uint64_t bytes);

    char* open_block_write(uint64_t* block_id);
    int update_block_write(uint64_t bytes);
    int close_block_write(uint64_t bytes);

    int zero_next_block();

    /* ---- Clocking ---- */

    uint64_t soclock_byte() const;

    /* ---- Accessors ---- */

    char read_write_mode() const { return rdwrt_; }

private:
    void init();
    void alloc_buf_ptrs();
    void dealloc_buf_ptrs();
    int check_pending_sod();
    int stop_close(bool unlock);

    /* ---- Member data ---- */

    char* curbuf_ = nullptr;
    uint64_t curbufsz_ = 0;
    uint64_t bytes_ = 0; /* bytes into current buffer */
    char rdwrt_ = 0;     /* 'r','R','w','W', or 0 */
    char marked_filled_ = 0;
    char sod_pending_ = 0;
    uint64_t sod_buf_ = 0;
    uint64_t sod_byte_ = 0;

    /* Block I/O support */
    std::vector<char*> buf_ptrs_;
    unsigned bufs_opened_ = 0;
    unsigned bufs_opened_max_ = 0;

#ifdef HAVE_CUDA
    /* CUDA stream for asynchronous memory copies.
       Allows overlap of H→D / D→H transfers with GPU compute kernels.
       Initialised lazily on first write/read, synchronised before
       mark_filled / returning data to caller. */
    cudaStream_t stream_ = nullptr;
#endif
};

} // namespace jue

#endif /* __JUESMBUF_IPCIO_HPP */
