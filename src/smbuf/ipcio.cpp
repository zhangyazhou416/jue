#include "smbuf/ipcio.hpp"

#include <sys/types.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "smbuf/ipcutil.h"

#ifdef HAVE_CUDA
#include "smbuf/ipcutil_cuda.h"
#include <cuda_runtime.h>
#endif

// #define _DEBUG 1

/* ---- CUDA stream helpers (must be before first use) ---- */

#ifdef HAVE_CUDA
static inline void stream_create(cudaStream_t& stream)
{
    if (!stream) {
        cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking);
    }
}
static inline void stream_destroy(cudaStream_t& stream)
{
    if (stream) {
        cudaStreamDestroy(stream);
        stream = nullptr;
    }
}
static inline cudaError_t stream_sync_checked(cudaStream_t stream)
{
    if (stream) {
        return cudaStreamSynchronize(stream);
    }
    return cudaSuccess;
}
#endif

namespace jue {

/* ====================================================================
   Construction / Destruction
   ==================================================================== */

IpcIO::IpcIO() : IpcBuf() { init(); }

IpcIO::~IpcIO()
{
#ifdef HAVE_CUDA
    stream_destroy(stream_);
#endif
    dealloc_buf_ptrs();
}

IpcIO::IpcIO(IpcIO&& other) noexcept : IpcBuf(std::move(other))
{
    curbuf_ = other.curbuf_;
    curbufsz_ = other.curbufsz_;
    bytes_ = other.bytes_;
    rdwrt_ = other.rdwrt_;
    marked_filled_ = other.marked_filled_;
    sod_pending_ = other.sod_pending_;
    sod_buf_ = other.sod_buf_;
    sod_byte_ = other.sod_byte_;
    buf_ptrs_ = std::move(other.buf_ptrs_);
    bufs_opened_ = other.bufs_opened_;
    bufs_opened_max_ = other.bufs_opened_max_;

#ifdef HAVE_CUDA
    stream_ = other.stream_;
    other.stream_ = nullptr;
#endif

    // Reset source
    other.curbuf_ = nullptr;
    other.curbufsz_ = 0;
    other.bytes_ = 0;
    other.rdwrt_ = 0;
    other.marked_filled_ = 0;
    other.sod_pending_ = 0;
    other.sod_buf_ = 0;
    other.sod_byte_ = 0;
    other.bufs_opened_ = 0;
    other.bufs_opened_max_ = 0;
}

IpcIO& IpcIO::operator=(IpcIO&& other) noexcept
{
    if (this != &other) {
        IpcBuf::operator=(std::move(other));
        dealloc_buf_ptrs();

#ifdef HAVE_CUDA
        stream_destroy(stream_);
        stream_ = other.stream_;
        other.stream_ = nullptr;
#endif

        curbuf_ = other.curbuf_;
        curbufsz_ = other.curbufsz_;
        bytes_ = other.bytes_;
        rdwrt_ = other.rdwrt_;
        marked_filled_ = other.marked_filled_;
        sod_pending_ = other.sod_pending_;
        sod_buf_ = other.sod_buf_;
        sod_byte_ = other.sod_byte_;
        buf_ptrs_ = std::move(other.buf_ptrs_);
        bufs_opened_ = other.bufs_opened_;
        bufs_opened_max_ = other.bufs_opened_max_;

        other.curbuf_ = nullptr;
        other.curbufsz_ = 0;
        other.bytes_ = 0;
        other.rdwrt_ = 0;
        other.marked_filled_ = 0;
        other.sod_pending_ = 0;
        other.sod_buf_ = 0;
        other.sod_byte_ = 0;
        other.bufs_opened_ = 0;
        other.bufs_opened_max_ = 0;
    }
    return *this;
}

/* ====================================================================
   Internal init / alloc / dealloc
   ==================================================================== */

void IpcIO::init()
{
    bytes_ = 0;
    rdwrt_ = 0;
    curbuf_ = nullptr;
    curbufsz_ = 0;
    marked_filled_ = 0;
    sod_pending_ = 0;
    sod_buf_ = 0;
    sod_byte_ = 0;
    bufs_opened_max_ = 0;
    bufs_opened_ = 0;
}

void IpcIO::alloc_buf_ptrs()
{
    uint64_t nbufs_val = get_nbufs();
    bufs_opened_max_ = static_cast<unsigned>(nbufs_val - 1);

#ifdef _DEBUG
    fprintf(stderr, "ipcio_alloc: nbufs=%lu\n", nbufs_val);
#endif

    buf_ptrs_.resize(nbufs_val);

#ifdef _DEBUG
    fprintf(stderr, "ipcio_alloc: buf_ptrs allocated\n");
#endif
}

void IpcIO::dealloc_buf_ptrs()
{
    buf_ptrs_.clear();
    buf_ptrs_.shrink_to_fit();
    bufs_opened_max_ = 0;
    bufs_opened_ = 0;
}

/* ====================================================================
   Lifetime
   ==================================================================== */

int IpcIO::create(key_t key,
                  uint64_t nbufs,
                  uint64_t bufsz,
                  unsigned num_read,
                  int device_id,
                  int shm_flags)
{
    if (IpcBuf::create(key, nbufs, bufsz, num_read, device_id, shm_flags) < 0) {
        fprintf(stderr, "ipcio_create: IpcBuf::create error\n");
        return -1;
    }
    init();
    return 0;
}

int IpcIO::connect(key_t key)
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_connect: IpcBuf::connect(key)\n");
#endif
    if (IpcBuf::connect(key) < 0) {
        fprintf(stderr, "ipcio_connect: IpcBuf::connect error\n");
        return -1;
    }
    init();
    return 0;
}

int IpcIO::disconnect()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_disconnect: IpcBuf::disconnect()\n");
#endif
#ifdef HAVE_CUDA
    stream_destroy(stream_);
#endif
    if (IpcBuf::disconnect() < 0) {
        fprintf(stderr, "ipcio_disconnect: IpcBuf::disconnect error\n");
        return -1;
    }
    init();
    return 0;
}

int IpcIO::destroy()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_destroy: init()\n");
#endif
#ifdef HAVE_CUDA
    stream_destroy(stream_);
#endif
    init();
#ifdef _DEBUG
    fprintf(stderr, "ipcio_destroy: IpcBuf::destroy()\n");
#endif
    return IpcBuf::destroy();
}

/* ====================================================================
   Open
   ==================================================================== */

int IpcIO::open(char rdwrt)
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_open: rdwrt=%c\n", rdwrt);
#endif

    if (rdwrt != 'R' && rdwrt != 'r' && rdwrt != 'w' && rdwrt != 'W') {
        fprintf(stderr, "ipcio_open: invalid rdwrt = '%c'\n", rdwrt);
        return -1;
    }

    if (rdwrt == 'w' || rdwrt == 'W') {
#ifdef _DEBUG
        fprintf(stderr, "ipcio_open: lock_write()\n");
#endif
        if (lock_write() < 0) {
            fprintf(stderr, "ipcio_open: error lock_write\n");
            return -1;
        }

        if (rdwrt == 'w') {
            if (disable_sod() < 0) {
                fprintf(stderr, "ipcio_open: error disable_sod failed\n");
                return -1;
            }
        }

#ifdef HAVE_CUDA
        if (get_device_id() >= 0)
            stream_create(stream_);
#endif

        rdwrt_ = rdwrt;
        alloc_buf_ptrs();
        return 0;
    }

    if (rdwrt == 'R') {
#ifdef _DEBUG
        fprintf(stderr, "ipcio_open: lock_read()\n");
#endif
        if (lock_read() < 0) {
            fprintf(stderr, "ipcio_open: error lock_read\n");
            return -1;
        }
    }

#ifdef HAVE_CUDA
    if (get_device_id() >= 0)
        stream_create(stream_);
#endif

    rdwrt_ = rdwrt;
    alloc_buf_ptrs();
    return 0;
}

/* ====================================================================
   Simplified API (P3)
   ==================================================================== */

int IpcIO::begin_writing()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_begin_writing:\n");
#endif
    // Open as active writer — lock_write + enter Writing state
    if (open('W') < 0) {
        fprintf(stderr, "ipcio_begin_writing: open('W') failed\n");
        return -1;
    }
    // Register start-of-data at the current write position.
    // The actual SOD flag is raised when the first buffer is filled.
    if (start(0) < 0) {
        fprintf(stderr, "ipcio_begin_writing: start(0) failed\n");
        close();
        return -1;
    }
    return 0;
}

int IpcIO::end_writing()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_end_writing: rdwrt=%c\n", rdwrt_);
#endif
    // If still writing, signal end-of-data and finalise
    if (rdwrt_ == 'W') {
        if (stop() < 0) {
            fprintf(stderr, "ipcio_end_writing: stop failed\n");
            return -1;
        }
    }
    // Unlock the writer
    if (rdwrt_ == 'w') {
        return close();
    }
    return 0;
}

int IpcIO::begin_reading()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_begin_reading:\n");
#endif
    // Open as active reader — lock_read, wait for reader slot
    return open('R');
}

int IpcIO::end_reading()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_end_reading:\n");
#endif
    // Unlock the reader
    return close();
}

/* ====================================================================
   SOD minimum
   ==================================================================== */

uint64_t IpcIO::sod_minimum() const
{
    uint64_t bufsz_val = get_bufsz();
    uint64_t minbuf = get_sod_minbuf();
    return minbuf * bufsz_val;
}

/* ====================================================================
   check_pending_sod
   ==================================================================== */

int IpcIO::check_pending_sod()
{
    /* If the SOD flag has not been raised return 0 */
    if (sod_pending_ == 0)
        return 0;

    /* The buffer we wish to raise SOD on has not yet been written */
    if (get_write_count() <= sod_buf_)
        return 0;

    /* Try to enable start of data on the sod_buf & sod byte */
    if (enable_sod(sod_buf_, sod_byte_) < 0) {
        fprintf(stderr, "ipcio_check_pending_sod: fail enable_sod\n");
        return -1;
    }

    sod_pending_ = 0;
    return 0;
}

/* ====================================================================
   start (enable SOD at a specific byte)
   ==================================================================== */

int IpcIO::start(uint64_t byte)
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_start: byte=%lu\n", byte);
#endif

    uint64_t bufsz_val = get_bufsz();

    if (rdwrt_ != 'w') {
        fprintf(stderr, "ipcio_start: invalid ipcio_t (%c)\n", rdwrt_);
        return -1;
    }

    sod_buf_ = byte / bufsz_val;
    sod_byte_ = byte % bufsz_val;
    sod_pending_ = 1;
    rdwrt_ = 'W';

    return check_pending_sod();
}

/* ====================================================================
   stop_close (internal)
   ==================================================================== */

int IpcIO::stop_close(bool unlock)
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_stop_close: unlock=%d rdwrt=%c\n", unlock, rdwrt_);
#endif

    if (rdwrt_ == 'W') {
#ifdef _DEBUG
        if (curbuf_)
            fprintf(stderr,
                    "ipcio_stop_close:W curbuf: %lu nextbuf: %lu %lu bytes\n",
                    get_sync_ptr()->w_buf_curr,
                    get_sync_ptr()->w_buf_next,
                    bytes_);
#endif

        /* If in WCHANGE state, call get_next_write which calls enable_sod */
        if (is_wchange()) {
            if (!curbuf_) {
                curbuf_ = get_next_write();
                if (!curbuf_) {
                    fprintf(stderr,
                            "ipcio_stop_close:W get_next_write failed to open buf\n");
                    return -1;
                }
                marked_filled_ = 0;
                bytes_ = 0;
            }
        }

        if (is_writing()) {
            // Ensure any multiple opened blocks are closed
            while (bufs_opened_ > 0) {
                uint64_t bufsz_val = get_bufsz();
#ifdef _DEBUG
                fprintf(stderr,
                        "ipcio_stop_close:W bufs_opened=%u, close_block_write(%lu)\n",
                        bufs_opened_,
                        bufsz_val);
#endif
                if (close_block_write(bufsz_val) < 0) {
                    fprintf(stderr,
                            "ipcio_stop_close:W failed to close buf bufs_opened=%u\n",
                            bufs_opened_);
                    return -1;
                }
            }

            if (enable_eod() < 0) {
                fprintf(stderr, "ipcio_stop_close:W error enable_eod\n");
                return -1;
            }

#ifdef HAVE_CUDA
            if (get_device_id() >= 0) {
                // Ensure all async H→D completed before publishing the data
                cudaError_t err = stream_sync_checked(stream_);
                if (err != cudaSuccess) {
                    fprintf(stderr,
                            "ipcio_stop_close:W cudaStreamSynchronize failed %s\n",
                            cudaGetErrorString(err));
                    return -1;
                }
            }
#endif
            if (mark_filled(bytes_) < 0) {
                fprintf(stderr, "ipcio_stop_close:W error mark_filled\n");
                return -1;
            }

            if (check_pending_sod() < 0) {
                fprintf(stderr, "ipcio_stop_close:W error check_pending_sod\n");
                return -1;
            }

            /* Ensure mark_filled is not called again for this buffer in write() */
            marked_filled_ = 1;

            if (bytes_ == get_bufsz()) {
#ifdef _DEBUG
                fprintf(stderr, "ipcio_stop_close:W last buffer was filled\n");
#endif
                curbuf_ = nullptr;
            }
        }

        rdwrt_ = 'w';

        if (!unlock)
            return 0;
    }

    if (rdwrt_ == 'w') {
        // Multi xfer process
        if (get_sync_ptr()->w_xfer > 0) {
            uint64_t prev_xfer = get_sync_ptr()->w_xfer - 1;
            /* Ensure w_buf points to buffer after the most recent EOD */
            get_sync_ptr()->w_buf_curr =
                get_sync_ptr()->e_buf[prev_xfer % JUESMBUF_XFERS] + 1;
            get_sync_ptr()->w_buf_next = get_sync_ptr()->w_buf_curr;
        }

        if (unlock_write() < 0) {
            fprintf(stderr, "ipcio_stop_close:w error unlock_write\n");
            return -1;
        }

        rdwrt_ = 0;
        return 0;
    }

    if (rdwrt_ == 'R') {
#ifdef _DEBUG
        fprintf(stderr, "ipcio_close:R unlock_read()\n");
#endif
        if (unlock_read() < 0) {
            fprintf(stderr, "ipcio_stop_close:R error unlock_read\n");
            return -1;
        }

        rdwrt_ = 0;
        return 0;
    }

    fprintf(stderr, "ipcio_stop_close: invalid rdwrt = '%c'\n", rdwrt_);
    return -1;
}

/* ====================================================================
   stop / close
   ==================================================================== */

int IpcIO::stop()
{
    if (rdwrt_ != 'W') {
        fprintf(stderr, "ipcio_stop: not writing!\n");
        return -1;
    }
    return stop_close(false);
}

int IpcIO::close() { return stop_close(true); }

/* ====================================================================
   is_open
   ==================================================================== */

bool IpcIO::is_open() const
{
    return rdwrt_ == 'R' || rdwrt_ == 'r' || rdwrt_ == 'w' || rdwrt_ == 'W';
}

/* ====================================================================
   Streaming write
   ==================================================================== */

int64_t IpcIO::write(char* ptr, uint64_t bytes)
{
#ifdef _DEBUG
    fprintf(stderr, "ipcio_write ptr=%p, bytes=%ld\n", static_cast<void*>(ptr), bytes);
#endif

    if (rdwrt_ != 'W' && rdwrt_ != 'w') {
        fprintf(stderr, "ipcio_write: invalid ipcio_t (%c)\n", rdwrt_);
        return -1;
    }

    uint64_t space = 0;
    uint64_t towrite = bytes;
    uint64_t bufsz_val = get_bufsz();

#ifdef HAVE_CUDA
    int dev_id = get_device_id();
    if (ipc_set_cuda_device(dev_id) < 0) {
        fprintf(stderr, "ipcio_write: set cuda device error\n");
        return -1;
    }
#endif

    while (bytes) {
        /* Check for a full buffer at the start so that if we exactly fill
           a buffer before exiting, the EOD flag can be raised before marking
           the buffer as filled in stop() */
        if (bytes_ == bufsz_val) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcio_write: buffer is filled, checking if already marked_filled\n");
#endif
            if (!marked_filled_) {
#ifdef _DEBUG
                fprintf(stderr,
                        "ipcio_write: buffer:%lu mark_filled\n",
                        get_sync_ptr()->w_buf_curr);
#endif
#ifdef HAVE_CUDA
                if (dev_id >= 0) {
                    // Ensure async H→D completed before publishing the data
                    cudaError_t sync_err = stream_sync_checked(stream_);
                    if (sync_err != cudaSuccess) {
                        fprintf(stderr,
                                "ipcio_write: cudaStreamSynchronize failed %s\n",
                                cudaGetErrorString(sync_err));
                        return -1;
                    }
                }
#endif
                if (mark_filled(bytes_) < 0) {
                    fprintf(stderr, "ipcio_write: error mark_filled\n");
                    return -1;
                }

                if (check_pending_sod() < 0) {
                    fprintf(stderr, "ipcio_write: error check_pending_sod\n");
                    return -1;
                }
            }

            curbuf_ = nullptr;
            bytes_ = 0;
            marked_filled_ = 1;
        }

        /* Write data to new curbuf */
        if (!curbuf_) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcio_write: buffer:%lu get_next_write\n",
                    get_sync_ptr()->w_buf_next);
#endif
            curbuf_ = get_next_write();
            if (!curbuf_) {
                fprintf(stderr, "ipcio_write: get_next_write error\n");
                return -1;
            }
            marked_filled_ = 0;
            bytes_ = 0;
        }

        /* Get empty size for write data */
        space = bufsz_val - bytes_;
        if (space > bytes) {
            space = bytes;
        }

#ifdef _DEBUG
        fprintf(stderr, "ipcio_write: space=%lu\n", space);
#endif

        if (space > 0) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcio_write: buffer:%lu offset:%lu count=%lu\n",
                    get_sync_ptr()->w_buf_curr,
                    bytes_,
                    space);
#endif

#ifdef HAVE_CUDA
            if (dev_id >= 0) {
#ifdef _DEBUG
                fprintf(stderr,
                        "ipcio_write: cudaMemcpyAsync (%p, %p, %lu, H2D, stream=%p)\n",
                        static_cast<void*>(curbuf_ + bytes_),
                        static_cast<void*>(ptr),
                        space,
                        static_cast<void*>(stream_));
#endif
                int err = cudaMemcpyAsync(
                    curbuf_ + bytes_, ptr, space, cudaMemcpyHostToDevice, stream_);
                if (err != cudaSuccess) {
                    /* Fail fast: silently dropping a copy would publish a
                       buffer full of stale/zeroed GPU memory to readers. */
                    fprintf(stderr,
                            "ipcio_write: cudaMemcpyAsync failed %s\n",
                            cudaGetErrorString(static_cast<cudaError_t>(err)));
                    return -1;
                }
                // Sync deferred to mark_filled() / stop_close() for overlap.
            } else
#endif
            {
#ifdef _DEBUG
                fprintf(stderr,
                        "ipcio_write: memcpy (%p, %p, %lu)\n",
                        static_cast<void*>(curbuf_ + bytes_),
                        static_cast<void*>(ptr),
                        space);
#endif
                memcpy(curbuf_ + bytes_, ptr, space);
            }

            bytes_ += space;
            ptr += space;
            bytes -= space;
        }
    }
    return static_cast<int64_t>(towrite);
}

/* ====================================================================
   Streaming read
   ==================================================================== */

int64_t IpcIO::read(char* ptr, uint64_t bytes)
{
    if (rdwrt_ != 'r' && rdwrt_ != 'R') {
        fprintf(stderr, "ipcio_read: invalid ipcio_t (rdwrt=%c)\n", rdwrt_);
        return -1;
    }

    uint64_t space = 0;
    uint64_t toread = bytes;

#ifdef HAVE_CUDA
    int dev_id = get_device_id();
    if (ipc_set_cuda_device(dev_id) < 0) {
        fprintf(stderr, "ipcio_read: set device error\n");
        return -1;
    }
#endif

    while (!eod()) {
        if (!curbuf_) {
            curbuf_ = get_next_read(&curbufsz_);

#ifdef _DEBUG
            fprintf(stderr,
                    "ipcio_read buffer:%lu %lu bytes\n",
                    get_sync_ptr()->reader[0].r_buf,
                    curbufsz_);
#endif
            if (!curbuf_) {
                /* Interrupt is a hard error; end-of-data is a normal short
                   read of everything buffered before the writer stopped. */
                if (was_interrupted()) {
                    fprintf(stderr, "ipcio_read: interrupted\n");
                    return -1;
                }
                break;
            }
            bytes_ = 0;
        }

        if (bytes) {
            space = curbufsz_ - bytes_;
            if (space > bytes) {
                space = bytes;
            }

            if (ptr) {
#ifdef HAVE_CUDA
                if (dev_id >= 0) {
#ifdef _DEBUG
                    fprintf(stderr,
                            "ipcio_read: cudaMemcpyAsync (%p, %p, %lu, D2H, stream=%p)\n",
                            static_cast<void*>(ptr),
                            static_cast<void*>(curbuf_ + bytes_),
                            space,
                            static_cast<void*>(stream_));
#endif
                    int err = cudaMemcpyAsync(
                        ptr, curbuf_ + bytes_, space, cudaMemcpyDeviceToHost, stream_);
                    if (err != cudaSuccess) {
                        /* Fail fast: the caller would otherwise consume data
                           that never reached host memory. */
                        fprintf(stderr,
                                "ipcio_read: cudaMemcpyAsync failed %s\n",
                                cudaGetErrorString(static_cast<cudaError_t>(err)));
                        return -1;
                    }
                    // Sync deferred to end of read() for overlap.
                } else
#endif
                {
#ifdef _DEBUG
                    fprintf(stderr,
                            "ipcio_read: memcpy (%p, %p, %lu)\n",
                            static_cast<void*>(ptr),
                            static_cast<void*>(curbuf_ + bytes_),
                            space);
#endif
                    memcpy(ptr, curbuf_ + bytes_, space);
                }
                ptr += space;
            }
            bytes_ += space;
            bytes -= space;
        }

        if (bytes_ == curbufsz_) {
            if (rdwrt_ == 'R' && mark_cleared() < 0) {
                fprintf(stderr, "ipcio_read: error mark_cleared\n");
                return -1;
            }
            curbuf_ = nullptr;
            bytes_ = 0;
        }

        if (bytes == 0)
            break;
    }

#ifdef HAVE_CUDA
    // Ensure all async D→H copies are complete before caller uses the data
    if (dev_id >= 0) {
        cudaError_t sync_err = stream_sync_checked(stream_);
        if (sync_err != cudaSuccess) {
            fprintf(stderr,
                    "ipcio_read: cudaStreamSynchronize failed %s\n",
                    cudaGetErrorString(sync_err));
            return -1;
        }
    }
#endif

    return static_cast<int64_t>(toread - bytes);
}

/* ====================================================================
   seek / tell
   ==================================================================== */

uint64_t IpcIO::tell() const
{
    int64_t current = -1;

    if (rdwrt_ == 'R' || rdwrt_ == 'r')
        current = tell_read();
    else if (rdwrt_ == 'W' || rdwrt_ == 'w')
        current = tell_write();

    if (current < 0) {
        fprintf(stderr, "ipcio_tell: failed tell mode=%c current=%ld\n", rdwrt_, current);
        return 0;
    }

    return static_cast<uint64_t>(current);
}

int64_t IpcIO::seek(int64_t offset, int whence)
{
    uint64_t current = tell();

#ifdef _DEBUG
    fprintf(stderr, "ipcio_seek: offset=%ld tell=%lu\n", offset, current);
#endif

    if (whence == SEEK_CUR)
        offset += static_cast<int64_t>(tell());

    if (static_cast<uint64_t>(current) < static_cast<uint64_t>(offset)) {
        /* Seeking forward is just like reading without the memcpy */
        if (read(nullptr, static_cast<uint64_t>(offset) - current) < 0) {
            fprintf(stderr,
                    "ipcio_seek: empty read %lu bytes error\n",
                    static_cast<uint64_t>(offset) - current);
            return -1;
        }
    } else if (static_cast<uint64_t>(offset) < current) {
        /* Can only go back to the beginning of the current buffer */
        uint64_t diff = current - static_cast<uint64_t>(offset);
        if (diff > bytes_) {
            fprintf(stderr, "ipcio_seek: %lu > max backwards %lu\n", diff, bytes_);
            return -1;
        }
        bytes_ -= diff;
    }

    return static_cast<int64_t>(tell());
}

/* ====================================================================
   Space queries
   ==================================================================== */

int64_t IpcIO::space_left() const
{
    uint64_t bufsz_val = get_bufsz();
    uint64_t nbufs_val = get_nbufs();
    uint64_t full_bufs_val = get_nfull();
    int64_t available_bufs = static_cast<int64_t>(nbufs_val - full_bufs_val);

#ifdef _DEBUG
    uint64_t clear_val = get_nclear();
    fprintf(
        stderr,
        "ipcio_space_left: full_bufs=%lu, clear_bufs=%lu, available_bufs=%ld, sum=%ld\n",
        full_bufs_val,
        clear_val,
        available_bufs,
        available_bufs * static_cast<int64_t>(bufsz_val));
#endif

    return available_bufs * static_cast<int64_t>(bufsz_val);
}

float IpcIO::percent_full() const
{
    uint64_t nbufs_val = get_nbufs();
    uint64_t full_bufs_val = get_nfull();
    return static_cast<float>(full_bufs_val) / static_cast<float>(nbufs_val);
}

uint64_t IpcIO::soclock_byte() const
{
    uint64_t bufsz_val = get_bufsz();
    return bufsz_val * soclock_buf_;
}

/* ====================================================================
   Block I/O: write
   ==================================================================== */

char* IpcIO::open_block_write(uint64_t* block_id)
{
    if (bytes_ != 0) {
        fprintf(stderr, "ipcio_open_block_write: bytes != 0\n");
        return nullptr;
    }

    if (curbuf_ && bufs_opened_ == 0) {
        fprintf(stderr, "ipcio_open_block_write: curbuf != 0\n");
        return nullptr;
    }

    if (rdwrt_ != 'W') {
        fprintf(stderr, "ipcio_open_block_write: rdwrt != W\n");
        return nullptr;
    }

    if (bufs_opened_ >= bufs_opened_max_) {
        fprintf(stderr,
                "ipcio_open_block_write: cannot open more than %u bufs\n",
                bufs_opened_max_);
        return nullptr;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcio_open_block_write: get_next_write()\n");
#endif

    char* buf_ptr = get_next_write();
    if (!buf_ptr) {
        fprintf(stderr,
                "ipcio_open_block_write: could not get next block rdwrt=%c\n",
                rdwrt_);
        return nullptr;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcio_open_block_write: saving buf_ptr=%p to buf_ptrs[%u]\n",
            static_cast<void*>(buf_ptr),
            bufs_opened_);
#endif

    /* Save this pointer in the stack */
    if (bufs_opened_ >= buf_ptrs_.size()) {
        buf_ptrs_.resize(bufs_opened_ + 1);
    }
    buf_ptrs_[bufs_opened_] = buf_ptr;

    /* Assign this to curbuf if required */
    if (bufs_opened_ == 0) {
        curbuf_ = buf_ptrs_[bufs_opened_];
        marked_filled_ = 0;
        bytes_ = 0;
    }

    bufs_opened_++;

#ifdef _DEBUG
    fprintf(stderr, "ipcio_open_block_write: get_write_index()\n");
#endif
    *block_id = get_write_index();

    return buf_ptr;
}

int IpcIO::zero_next_block()
{
    if (rdwrt_ != 'W') {
        fprintf(stderr, "ipcio_zero_next_block: rdwrt != W\n");
        return -1;
    }

    return zero_next_write();
}

int IpcIO::update_block_write(uint64_t bytes)
{
    if (bytes_ != 0) {
        fprintf(stderr, "ipcio_update_block_write: bytes [%lu] != 0\n", bytes_);
        return -1;
    }

    if (!curbuf_) {
        fprintf(stderr, "ipcio_update_block_write: curbuf == 0\n");
        return -1;
    }

    if (rdwrt_ != 'W') {
        fprintf(stderr, "ipcio_update_block_write: rdwrt != W\n");
        return -1;
    }

    if (bytes_ + bytes > get_bufsz()) {
        fprintf(
            stderr,
            "ipcio_update_block_write: wrote more bytes than space! [%lu + %lu] > %lu\n",
            bytes_,
            bytes,
            get_bufsz());
        return -1;
    }

    bytes_ += bytes;
    return 0;
}

int IpcIO::close_block_write(uint64_t bytes)
{
    if (update_block_write(bytes) < 0) {
        fprintf(stderr, "ipcio_close_block_write: update_block_write failed\n");
        return -1;
    }

    if (!marked_filled_) {
        if (mark_filled(bytes_) < 0) {
            fprintf(stderr, "ipcio_close_block_write: error mark_filled\n");
            return -2;
        }

        if (check_pending_sod() < 0) {
            fprintf(stderr, "ipcio_close_block_write: error check_pending_sod\n");
            return -3;
        }

        bufs_opened_--;

        if (bufs_opened_ == 0) {
            if (!buf_ptrs_.empty())
                buf_ptrs_[0] = nullptr;
            curbuf_ = nullptr;
            marked_filled_ = 1;
            bytes_ = 0;
        } else {
            // Shift the curbuf ptrs down 1, discarding the first
            for (unsigned idx = 0; idx < bufs_opened_; idx++)
                buf_ptrs_[idx] = buf_ptrs_[idx + 1];
            if (bufs_opened_ < buf_ptrs_.size())
                buf_ptrs_[bufs_opened_] = nullptr;

            curbuf_ = buf_ptrs_[0];
            marked_filled_ = 0;
            bytes_ = 0;
        }
    }
    return 0;
}

/* ====================================================================
   Block I/O: read
   ==================================================================== */

char* IpcIO::open_block_read(uint64_t* curbufsz, uint64_t* block_id)
{
    if (bytes_ != 0) {
        fprintf(stderr, "ipcio_open_block_read: bytes != 0\n");
        return nullptr;
    }

    if (curbuf_) {
        fprintf(stderr, "ipcio_open_block_read: curbuf != 0\n");
        return nullptr;
    }

    if (rdwrt_ != 'r' && rdwrt_ != 'R') {
        fprintf(stderr, "ipcio_open_block_read: rdwrt != [rR]\n");
        return nullptr;
    }

    // Test for EOD
    if (eod()) {
        fprintf(stderr, "ipcio_open_block_read: eod true, returning null ptr\n");
        return nullptr;
    }

    curbuf_ = get_next_read(&curbufsz_);

    if (!curbuf_) {
        /* A clean EOD stop (ring-level guard) is not an error */
        if (!eod())
            fprintf(stderr,
                    "ipcio_open_block_read: could not get next block rdwrt=%c\n",
                    rdwrt_);
        return nullptr;
    }

    *block_id = get_read_index();
    *curbufsz = curbufsz_;

    bytes_ = 0;

    return curbuf_;
}

int IpcIO::close_block_read(uint64_t bytes)
{
    if (bytes_ != 0) {
        fprintf(stderr, "ipcio_close_block_read: bytes != 0\n");
        return -1;
    }

    if (!curbuf_) {
        fprintf(stderr, "ipcio_close_block_read: curbuf == 0\n");
        return -1;
    }

    if (rdwrt_ != 'R') {
        fprintf(stderr, "ipcio_close_block_read: rdwrt != R\n");
        return -1;
    }

    if (bytes != curbufsz_) {
        fprintf(stderr,
                "ipcio_close_block_read: WARNING! bytes [%lu] != curbufsz [%lu]\n",
                bytes,
                curbufsz_);
    }

    bytes_ += bytes;

    if (bytes_ == curbufsz_) {
        if (mark_cleared() < 0) {
            fprintf(stderr, "ipcio_close_block_read: error mark_cleared\n");
            return -1;
        }
        curbuf_ = nullptr;
        bytes_ = 0;
    }
    return 0;
}

} // namespace jue
