#ifndef __JUESMBUF_IPCBUF_HPP
#define __JUESMBUF_IPCBUF_HPP

/* ************************************************************************

   IpcBuf - a C++ class for creation and management of a ring buffer
   in shared memory, with System V semaphore synchronization.

   Replaces the C ipcbuf_t struct and associated free functions.

   ************************************************************************ */

#include "smbuf/ipcsync.h"

#include <stdint.h>
#include <sys/types.h>
#include <vector>

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif

namespace jue {

/* ***********************************************************************

   State enum — matches the ipcbuf_t state constants used in shared memory

   *********************************************************************** */
enum class State : int {
    DISCONNECTED = 0, /* IPCBUF_DISCON  */
    VIEWER = 1,       /*  IPCBUF_VIEWER  */
    WRITER = 2,       /*  IPCBUF_WRITER  */
    WRITING = 3,      /*  IPCBUF_WRITING */
    WCHANGE = 4,      /* IPCBUF_WCHANGE */
    READER = 5,       /*  IPCBUF_READER  */
    READING = 6,      /*  IPCBUF_READING */
    RSTOP = 7,        /*  IPCBUF_RSTOP   */
    VIEWING = 8,      /*  IPCBUF_VIEWING */
    VSTOP = 9         /*  IPCBUF_VSTOP   */
};

/*! Return a human-readable name for a State value */
const char* state_name(State s);

/* ***********************************************************************

   IpcBuf — ring buffer in shared memory

   Manages creation, connection, and destruction of a ring buffer in
   System V shared memory. Provides writer, reader, and viewer operations
   synchronized via System V semaphores.

   Not copyable — shared memory and semaphore resources are unique.
   Movable — ownership can be transferred.

   Concurrency contract:
     * One role per process instance: a single writer XOR up to n_readers
       readers (plus any number of non-consuming viewers). A single IpcBuf
       object is NOT safe for concurrent use by multiple threads —
       serialize access externally or use one object per thread.
     * Cross-process safety is provided: a crashed reader cannot deadlock
       the writer (its clear tickets are abandoned when liveness is lost),
       and blocking waits abort within ~200 ms of the registered interrupt
       flag being raised.

   Failure contract:
     * Blocking calls (get_next_write, get_next_read, zero_next_write,
       get_next_readable) return nullptr on abort; call was_interrupted()
       to distinguish "the registered interrupt flag was raised" from
       end-of-data or a hard error.

   *********************************************************************** */
class IpcBuf
{
public:
    /* ---- Construction / Destruction ---- */

    IpcBuf();
    virtual ~IpcBuf();

    /* Disallow copy */
    IpcBuf(const IpcBuf&) = delete;
    IpcBuf& operator=(const IpcBuf&) = delete;

    /* Allow move */
    IpcBuf(IpcBuf&& other) noexcept;
    IpcBuf& operator=(IpcBuf&& other) noexcept;

    /* ---- Lifetime (connect / disconnect / destroy) ---- */

    /*! Create a new ring buffer in shared memory.
     *  @param device_id  GPU device number, no gpu set -1
     *  @param shm_flags  extra flags (e.g. SHM_HUGETLB) OR'd with the
     *                    default IPC flags. Default 0 = no extra flags. */
    int create(key_t key,
               uint64_t nbufs,
               uint64_t bufsz,
               unsigned num_readers,
               int device_id = -1,
               int shm_flags = 0);

    /*! Connect to an already created ipcsync_t struct in shared memory */
    int connect(key_t key);

    /*! Disconnect from a previously connected ipcsync_t struct in shared memory */
    int disconnect();

    /*! Destroy the ring buffer space, semaphores, and shared memory */
    int destroy();

    /* ---- Writer operations ---- */

    /*! Lock this process in as the data writer */
    int lock_write();

    /*! Unlock this process as the data writer */
    int unlock_write();

    /*! Disable the start-of-data flag */
    int disable_sod();

    /*! Enable the start-of-data flag */
    int enable_sod(uint64_t start_buf, uint64_t start_byte);

    /*! Enable the end-of-data flag */
    int enable_eod();

    /*! Get the next empty buffer available for writing */
    char* get_next_write();

    /*! Zero the contents of the next write buffer */
    int zero_next_write();

    /*! Declare that the last buffer has been filled with nbytes bytes */
    int mark_filled(uint64_t nbytes);

    /*! Return the write buffer byte offset from the start of the transfer */
    int64_t tell_write() const;

    /* ---- Reader operations ---- */

    /*! Lock this process in as the data reader */
    int lock_read();

    /*! Unlock this process as the data reader */
    int unlock_read();

    /*! Get the next full buffer, and the number of bytes in it */
    char* get_next_read(uint64_t* bytes);

    /*! Gets the next full buffer without modifying the ring buffer state */
    char* get_next_readable(uint64_t* bytes, char* interrupt);

    /*! Declare that the last buffer has been cleared and can be recycled */
    int mark_cleared();

    /*! Return the read buffer byte offset from the start of the transfer */
    int64_t tell_read() const;

    /* ---- State queries ---- */

    State get_state() const { return state_; }
    void set_state(State s) { state_ = s; }

    bool is_writer() const;
    bool is_writing() const;
    bool is_wchange() const;
    bool is_reader() const;
    bool sod() const;
    bool eod() const;

    int get_iread() const { return iread_; }

    /* ---- Property accessors ---- */

    uint64_t get_nbufs() const;
    uint64_t get_bufsz() const;
    int get_device_id() const;
    unsigned get_nreaders() const;

    uint64_t get_write_count() const;
    uint64_t get_write_index() const;
    uint64_t get_write_byte_xfer() const;
    uint64_t get_write_count_xfer() const;

    uint64_t get_read_count() const;
    uint64_t get_read_count_iread(unsigned iread) const;
    uint64_t get_read_index() const;

    uint64_t get_nclear() const;
    uint64_t get_nclear_iread(int iread) const;
    uint64_t get_nfull() const;
    uint64_t get_nfull_iread(int iread) const;

    uint64_t get_sodack() const;
    uint64_t get_sodack_iread(int iread) const;
    uint64_t get_eodack() const;
    uint64_t get_eodack_iread(int iread) const;

    int get_reader_conn() const;
    int get_reader_conn_iread(int iread) const;

    int get_read_sem_count() const;
    int get_write_sem_count() const;

    uint64_t get_sod_minbuf() const;

    /* ---- SOD clocking ---- */

    uint64_t set_soclock_buf();

    /* ---- Memory management ---- */

    int lock_buffers();   /* mlock shared memory into RAM (requires root) */
    int unlock_buffers(); /* munlock (allow swap) */
    int page_buffers();   /* zero-fill all buffers, page them into RAM */

    /* ---- Reset ---- */

    int reset();
    int hard_reset();

    /* ---- Raw access (for CUDA interop and direct buffer access) ---- */

    ipcsync_t* get_sync_ptr() { return sync_; }
    const ipcsync_t* get_sync_ptr() const { return sync_; }

    char** get_buffer_ptrs() { return buffer_.data(); }
    char* const* get_buffer_ptrs() const { return buffer_.data(); }
    char* get_buffer_ptr(uint64_t idx) { return buffer_[idx]; }

    int* get_semid_data_ptr() { return semid_data_.data(); }
    int get_semid_data_at(int i) const { return semid_data_[i]; }

    int get_syncid() const { return syncid_; }
    int get_semid_connect() const { return semid_connect_; }

    uint64_t get_xfer() const { return xfer_; }
    void set_xfer(uint64_t x) { xfer_ = x; }

    uint64_t get_viewbuf() const { return viewbuf_; }
    void set_viewbuf(uint64_t v) { viewbuf_ = v; }

    /* ---- Per-buffer metadata (layout v3) ---- */

    /*! Attach writer-defined metadata to the buffer currently being
     *  written (the one the next mark_filled will publish). Call between
     *  get_next_write/open_block and mark_filled/close_block. The slot is
     *  written before the block's full tickets are issued, so readers see
     *  the metadata together with the data (see ipcsync.h for ordering).
     *  Requires the writer role; returns -1 otherwise. */
    int set_block_meta(uint64_t seq,
                       uint64_t user0 = 0,
                       uint64_t user1 = 0,
                       uint32_t flags = 0);

    /*! Metadata of the block most recently returned by get_next_read /
     *  get_next_readable (reader and viewer paths). Returns nullptr when
     *  no block has been handed over yet. The pointer is valid until the
     *  next blocking read call — copy it if you keep it. */
    const ipcbufmeta_t* get_block_meta() const;

    /* ---- Writer drop policy ---- */

    /*! What the writer does when a READING reader falls behind. */
    enum class DropPolicy : int {
        NEVER = 0,   /* backpressure: block until the reader clears (default) */
        LAGGING = 1, /* reclaim slots from readers whose lag has reached
                        the threshold; they skip data and detect it via
                        was_dropped() on their next get_next_read */
    };

    /*! Choose the writer's behaviour when a READING reader falls behind.
     *  NEVER (default): block until the reader clears — backpressure, the
     *  historic contract. LAGGING: stop waiting on readers whose lag
     *  (w_buf_next - r_buf) has reached max_lag_blocks — their slots are
     *  reclaimed and the reader skips data, detecting it via was_dropped().
     *  max_lag_blocks == 0 means "one full ring" (the wrap point). */
    void set_drop_policy(DropPolicy policy, uint64_t max_lag_blocks = 0);

    /*! The configured drop policy (default NEVER) */
    DropPolicy get_drop_policy() const { return drop_policy_; }

    /*! The configured lag threshold (0 = automatic: nbufs) */
    uint64_t get_drop_max_lag() const { return drop_max_lag_; }

    /*! Distance between reader `iread` and the writer's next slot:
     *  w_buf_next - r_buf. A keeping-up reader sits in [1, nbufs); a lag
     *  of >= nbufs means the ring has wrapped onto this reader. Writers
     *  and monitors use it per reader slot; a reader can pass its own
     *  index (or -1 for its assigned slot). */
    uint64_t lag_blocks(int iread) const;

    /*! True when the most recent get_next_read re-anchored this reader
     *  because the writer lapped it (drop policy reclaimed its slots, or
     *  a transfer-boundary reclaim skipped it): the blocks in between are
     *  gone. Reset at the start of every blocking call, like interrupted_. */
    bool was_dropped() const { return dropped_; }

    /* ---- Interruptible blocking ---- */

    /*! Register an async-signal-safe stop flag (e.g. set to 1 by a SIGINT
     *  handler; volatile sig_atomic_t is volatile int on Linux). All
     *  blocking waits — get_next_write, zero_next_write, get_next_read,
     *  get_next_readable — wake within ~200 ms, see the flag, and abort
     *  with an error instead of parking in the kernel until data flows. */
    void set_interrupt(volatile int* flag) { interrupt_ = flag; }
    const volatile int* get_interrupt() const { return interrupt_; }

    /* ---- Failure diagnostics ---- */

    /*! True when the most recent blocking call (get_next_write,
     *  get_next_read, get_next_readable, zero_next_write) returned early
     *  because the registered interrupt flag was raised — as opposed to
     *  reaching end-of-data or a hard error. Cleared at the start of each
     *  blocking call. */
    bool was_interrupted() const { return interrupted_; }

protected:
    /* ---- Internal helpers ---- */

    /* Allocate shared memory for the sync structure */
    int sync_get(key_t key, uint64_t nbufs, int flag);

    /* Get semaphores and attach to ring buffer segments */
    int buf_get(int flag, int n_readers);

    /* Release all shared-memory segments and semaphore sets. Safe to call
       on a partially-created block: vector entries are -1/nullptr
       initialized before allocation, so missing resources are skipped.
       Shared by destroy() and the create() error path. */
    void teardown_resources();

    /* Block until buffer slot `ibuf` can be reused: consume one clear
       ticket from every attached reader; if no reader is attached,
       wait for one to connect (backpressure) rather than overwrite.
       Returns false when a registered interrupt flag was raised. */
    bool wait_for_clear(uint64_t ibuf);

    /* Compute byte offset from start of transfer */
    uint64_t tell(uint64_t bufnum) const;

    void move_from(IpcBuf&& other) noexcept;

    /* Shared work function behind get_next_read: handles both the reader
       path (full-ticket decrement, SOD ack) and the viewer path (non-
       consuming, futex-sliced wait). Static so it can manipulate
       interrupted_ without a public setter. */
    static char* get_next_read_work(IpcBuf* id, uint64_t* bytes, int flag);

    /* Set when a registered interrupt flag aborted the most recent
       blocking call; cleared at the start of every blocking call. */
    bool interrupted_ = false;

    /* Set when the most recent get_next_read re-anchored this reader at
       the oldest intact block because the writer had lapped it (drop
       policy or reclaim): the blocks in between were skipped. Cleared at
       the start of every blocking call. */
    bool dropped_ = false;

    /* Per-buffer metadata slots in shm (layout v3). The writer stores the
       metadata for the block it is filling here; readers read the slot of
       the block last handed over by get_next_read / get_next_readable. */
    ipcbufmeta_t* meta_ = nullptr;

    /* Global block number (pre-modulo) of the block most recently handed
       over by get_next_read / get_next_readable; indexes meta_. */
    uint64_t last_read_buf_ = 0;

    /* Writer-side behaviour when a READING reader falls behind (default
       NEVER = backpressure). drop_max_lag_ == 0 resolves to nbufs. */
    DropPolicy drop_policy_ = DropPolicy::NEVER;
    uint64_t drop_max_lag_ = 0;

    /* ---- Member data ---- */

    State state_ = State::DISCONNECTED;
    int iread_ = -1; /* reader index, -1 = not a reader */
    uint64_t xfer_ = 0;
    uint64_t viewbuf_ = 0;
    uint64_t soclock_buf_ = 0;

    /* Registered by set_interrupt: blocking waits abort (within ~200 ms)
       once *interrupt_ becomes non-zero. Not owned. */
    volatile int* interrupt_ = nullptr;

    /* Shared memory — sync_ points into shm (not owned, shmdt'd on disconnect) */
    ipcsync_t* sync_ = nullptr;

    /* Dynamically managed arrays (process-local) */
    std::vector<int> semid_data_; /* semaphore IDs, one per reader */
    std::vector<int> shmid_;      /* ring buffer shared memory IDs */
    std::vector<char*> buffer_;   /* base addresses of sub-blocks */
    std::vector<void*> shm_addr_; /* shm addresses (for CUDA path) */

    /* Pointers into shared memory (after ipcsync_t) — not owned, do not free */
    char* count_ = nullptr;   /* pending xfer count per buffer */
    key_t* shmkey_ = nullptr; /* shared memory keys (one per buffer) */

#ifdef HAVE_CUDA
    /* cudaIpcMemHandle_t slots embedded in the sync shm (one per buffer).
       Eliminates per-buffer shmget/shmat for the handle exchange.
       Only valid when on_device_id >= 0. */
    cudaIpcMemHandle_t* cuda_handles_ = nullptr;
#endif

    /* System V IPC identifiers */
    int syncid_ = -1;
    int semid_connect_ = -1;
};

} // namespace jue

#endif /* __JUESMBUF_IPCBUF_HPP */
