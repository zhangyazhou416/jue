#include "smbuf/ipcbuf.hpp"

#include <strings.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/sem.h>
#include <sys/shm.h>

#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#include <sched.h>
#include <sys/select.h>
#include <ctime>

#include "smbuf/ipcutil.h"

#ifdef HAVE_CUDA
#include "smbuf/ipcutil_cuda.h"
#endif

// #define _DEBUG 1

namespace {

void float_sleep(float seconds)
{
    struct timeval t;
    t.tv_sec = static_cast<int>(seconds);
    seconds -= t.tv_sec;
    t.tv_usec = static_cast<int>(seconds * 1e6);
    select(0, nullptr, nullptr, nullptr, &t);
}

/* Round up to a multiple of `a` (a must be a power of two; all alignof
   results are). Used to place the per-buffer arrays inside the sync shm
   segment at naturally aligned offsets. */
inline size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

/* ---- Blocking helpers (replaces System V semop blocking) ----

   Fast path is a user-space atomic (no syscall); under contention we
   spin briefly for the cache-hot case, then sleep in the kernel on a
   futex so a stalled peer does not burn a CPU core. The counters live
   in shared memory, so the futex key (shmem inode + offset) is the
   same in every attached process. */

static int get_optimal_spin_limit()
{
    static int limit = -1;
    static bool initialized = false;

    if (!initialized) {
        limit = 1000;
        const char* env = getenv("JUE_SPIN_LIMIT");
        if (env && *env) {
            long val = atol(env);
            if (val >= 0) {
                limit = static_cast<int>(val);
            }
        }
        initialized = true;
    }
    return limit;
}

/* CPU relax for short spin loops */
static inline void cpu_relax()
{
#if defined(__x86_64__)
    __asm__ volatile("pause");
#elif defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}

#ifdef __linux__
/* Raw futex wrappers — shared (not PRIVATE) mode: the counters live in
   SysV shared memory and are shared between processes. timeout_ms == 0
   waits forever; otherwise the wait is abandoned after the slice. */
static inline int futex_wait(int* addr, int expected, int timeout_ms)
{
    struct timespec ts;
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
    return static_cast<int>(syscall(
        SYS_futex, addr, FUTEX_WAIT, expected, timeout_ms ? &ts : nullptr, nullptr, 0));
}

static inline int futex_wake(int* addr)
{
    return static_cast<int>(syscall(SYS_futex, addr, FUTEX_WAKE, 1, nullptr, nullptr, 0));
}
#endif

/* True when a registered stop flag has been raised (e.g. by a SIGINT
   handler). Blocking waits check this between futex slices so a signal
   can abort them even when no data ever flows. */
static inline bool interrupt_raised(const volatile int* flag) { return flag && *flag; }

/* True when the ring's connect semaphore set is gone: the IPC objects
   were removed (destroy / dada_cleanup) while this process was parked.
   Waiting code uses this to fail instead of spinning forever on a
   segment nobody can wake it from.  EIDRM: set removed; EINVAL: stale
   identifier after the key was re-created. */
static bool ring_gone(int semid_connect)
{
    if (semid_connect < 0)
        return false;
    int rc = semctl(semid_connect, 0, GETVAL);
    return rc < 0 && (errno == EINVAL || errno == EIDRM);
}

/* Decrement an atomic counter, blocking until counter > 0.
   Replaces semop(sem, -1, 0) — the kernel-blocking decrement.
   Uses GCC __atomic_* builtins (header-free, C/C++ compatible).

   With `interrupt`, sleeps in 200 ms futex slices and returns -1 as soon
   as the flag is raised; without it, waits indefinitely.

   NB: must be a while(true) loop — in a do..while, `continue` jumps to
   the condition, which would run the CAS with a stale old_val of 0 and
   an uninitialized new_val, "succeed", and corrupt the counter. */
static inline int atomic_blocking_decrement(int* counter,
                                            const volatile int* interrupt = nullptr,
                                            int probe_semid = -1)
{
    const int spin_limit = get_optimal_spin_limit();
    int spins = 0;

    while (true) {
        if (interrupt_raised(interrupt))
            return -1;

        int old_val = __atomic_load_n(counter, __ATOMIC_SEQ_CST);
        if (old_val > 0) {
            int new_val = old_val - 1;
            if (__atomic_compare_exchange_n(
                    counter, &old_val, new_val, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                return new_val;
            continue; /* raced with another update — retry immediately */
        }

        if (spins < spin_limit) {
            cpu_relax();
            spins++;
        } else {
#ifdef __linux__
            /* Sleep until the value changes or the increment side wakes
               us. EAGAIN (value moved), 0 (woken) or EINTR all simply
               fall through and re-examine the counter.  With a probe
               semaphore the slice is bounded so a destroyed ring can be
               noticed instead of sleeping forever. */
            futex_wait(counter, old_val, (interrupt || probe_semid >= 0) ? 200 : 0);
#else
            sched_yield();
#endif
            if (ring_gone(probe_semid))
                return -1; /* ring destroyed underneath us */
        }
    }
}

/* Increment an atomic counter by delta and wake one waiting consumer.
   The wake is unconditional: with at most one consumer parked per
   counter this is the lost-wakeup-free protocol (a WAITERS-bit
   optimization could skip the syscall when nobody waits, at the cost
   of a much subtler protocol). */
static inline void atomic_wake_add(int* counter, int delta)
{
    __atomic_fetch_add(counter, delta, __ATOMIC_SEQ_CST);
#ifdef __linux__
    futex_wake(counter);
#endif
}

/* True when a reader process currently holds reader slot `semid'.
   READER_CONN starts at 1; lock_read decrements it to 0 for as long as
   the reader is attached. SEM_UNDO restores it if the reader crashes,
   so this doubles as reader-liveness detection. */
static bool reader_connected(int semid)
{
    return semid > -1 && semctl(semid, JUESMBUF_READER_CONN_SEM, GETVAL) == 0;
}

/* Take one "buffer cleared" ticket from reader `semid', abandoning the
   wait if that reader disconnects (or crashes) while we are parked, or
   if the interrupt flag is raised. `r_state' (when given) lets us bail
   out on a reader that will never post a ticket for the slots we are
   holding: an RSTOP reader has already finished its stream. A reader in
   state READER (locked, before its first get_next_read) still parks us —
   its first read joins the writer's current stream and consumes
   immediately, so backpressure holds and the join window cannot overrun
   the ring under it. Returns true when the ticket was taken. */
static bool
take_clear_ticket(int* clear_count,
                  int semid,
                  const volatile int* interrupt = nullptr,
                  const volatile int* r_state = nullptr)
{
    const int spin_limit = get_optimal_spin_limit();
    int spins = 0;

    while (true) {
        if (interrupt_raised(interrupt))
            return false;

        int old_val = __atomic_load_n(clear_count, __ATOMIC_SEQ_CST);
        if (old_val > 0) {
            int new_val = old_val - 1;
            if (__atomic_compare_exchange_n(clear_count,
                                            &old_val,
                                            new_val,
                                            1,
                                            __ATOMIC_SEQ_CST,
                                            __ATOMIC_SEQ_CST))
                return true;
            continue; /* raced with another update — retry immediately */
        }

        if (!reader_connected(semid))
            return false; /* reader is gone — stop waiting on it */

        if (r_state && *r_state != static_cast<int>(jue::State::READING) &&
            *r_state != static_cast<int>(jue::State::READER))
            return false; /* attached but will never clear again (RSTOP) */

        if (spins < spin_limit) {
            cpu_relax();
            spins++;
        } else {
#ifdef __linux__
            /* Bounded slice: on timeout we re-check reader liveness. */
            futex_wait(clear_count, old_val, 200);
#else
            float_sleep(0.2);
#endif
        }
    }
}

/* Sleep until at least one configured reader is connected, so the
   writer applies backpressure instead of overwriting data that nobody
   has consumed yet. Returns false when the interrupt flag is raised. */
static bool wait_for_any_reader_connected(const std::vector<int>& semids,
                                          int semid_connect,
                                          const volatile int* interrupt = nullptr)
{
    while (true) {
        for (int semid : semids) {
            if (reader_connected(semid))
                return true;
        }
        if (interrupt_raised(interrupt))
            return false;
        if (ring_gone(semid_connect)) {
            fprintf(stderr, "ipcbuf: ring destroyed while waiting for a reader\n");
            return false;
        }
        float_sleep(0.05);
    }
}

} // anonymous namespace

namespace jue {

/* ====================================================================
   State name helper
   ==================================================================== */

const char* state_name(State s)
{
    switch (s) {
    case State::DISCONNECTED:
        return "DISCON";
    case State::VIEWER:
        return "VIEWER";
    case State::WRITER:
        return "WRITER";
    case State::WRITING:
        return "WRITING";
    case State::WCHANGE:
        return "WCHANGE";
    case State::READER:
        return "READER";
    case State::READING:
        return "READING";
    case State::RSTOP:
        return "RSTOP";
    case State::VIEWING:
        return "VIEWING";
    case State::VSTOP:
        return "VSTOP";
    default:
        return "UNKNOWN";
    }
}

/* ====================================================================
   Construction / Destruction
   ==================================================================== */

IpcBuf::IpcBuf()
    : state_(State::DISCONNECTED),
      iread_(-1),
      xfer_(0),
      viewbuf_(0),
      soclock_buf_(0),
      sync_(nullptr),
      syncid_(-1),
      semid_connect_(-1)
{
}

IpcBuf::~IpcBuf()
{
    if (state_ != State::DISCONNECTED) {
        disconnect();
    }
}

IpcBuf::IpcBuf(IpcBuf&& other) noexcept { move_from(std::move(other)); }

IpcBuf& IpcBuf::operator=(IpcBuf&& other) noexcept
{
    if (this != &other) {
        // Disconnect current resources first
        if (state_ != State::DISCONNECTED) {
            disconnect();
        }
        move_from(std::move(other));
    }
    return *this;
}

void IpcBuf::move_from(IpcBuf&& other) noexcept
{
    state_ = other.state_;
    iread_ = other.iread_;
    xfer_ = other.xfer_;
    viewbuf_ = other.viewbuf_;
    soclock_buf_ = other.soclock_buf_;
    interrupted_ = other.interrupted_;
    dropped_ = other.dropped_;
    last_read_buf_ = other.last_read_buf_;
    drop_policy_ = other.drop_policy_;
    drop_max_lag_ = other.drop_max_lag_;
    sync_ = other.sync_;
    syncid_ = other.syncid_;
    semid_connect_ = other.semid_connect_;

    semid_data_ = std::move(other.semid_data_);
    shmid_ = std::move(other.shmid_);
    buffer_ = std::move(other.buffer_);
    shm_addr_ = std::move(other.shm_addr_);
    count_ = other.count_;
    shmkey_ = other.shmkey_;
    meta_ = other.meta_;
#ifdef HAVE_CUDA
    cuda_handles_ = other.cuda_handles_;
#endif

    // Reset source to a fully pristine disconnected state
    other.state_ = State::DISCONNECTED;
    other.iread_ = -1;
    other.xfer_ = 0;
    other.viewbuf_ = 0;
    other.soclock_buf_ = 0;
    other.interrupted_ = false;
    other.dropped_ = false;
    other.last_read_buf_ = 0;
    other.drop_policy_ = DropPolicy::NEVER;
    other.drop_max_lag_ = 0;
    other.sync_ = nullptr;
    other.syncid_ = -1;
    other.semid_connect_ = -1;
    other.count_ = nullptr;
    other.shmkey_ = nullptr;
    other.meta_ = nullptr;
#ifdef HAVE_CUDA
    other.cuda_handles_ = nullptr;
#endif
}

/* ====================================================================
   Internal: sync_get — allocate shared memory for the sync struct
   ==================================================================== */

int IpcBuf::sync_get(key_t key, uint64_t nbufs, int flag)
{
    /* Lay out the sync segment: ipcsync_t, then per-buffer occupancy
       counters, then per-buffer shm keys — and, on the CUDA path, one
       cudaIpcMemHandle_t slot per buffer — then the per-buffer metadata
       slots (layout v3). The count_ region is a byte array; the shmkey_
       region starts at the next multiple of alignof(key_t), so non-
       multiple-of-4 nbufs no longer produce misaligned key_t access
       (previously the byte array flowed straight into the key_t array),
       and the meta array is 8-byte aligned after everything else. The
       exact same computation must be used by the creating and the
       connecting process. */
    size_t off_shmkey = align_up(sizeof(ipcsync_t) + nbufs, alignof(key_t));
#ifdef HAVE_CUDA
    size_t off_cuda =
        align_up(off_shmkey + nbufs * sizeof(key_t), alignof(cudaIpcMemHandle_t));
    size_t off_meta =
        align_up(off_cuda + nbufs * sizeof(cudaIpcMemHandle_t), alignof(ipcbufmeta_t));
#else
    size_t off_meta = align_up(off_shmkey + nbufs * sizeof(key_t), alignof(ipcbufmeta_t));
#endif
    size_t required = off_meta + nbufs * sizeof(ipcbufmeta_t);

    sync_ = static_cast<ipcsync_t*>(ipc_alloc(key, required, flag, &syncid_));
    if (sync_ == nullptr) {
        fprintf(stderr, "ipcsync_get: ipc_alloc error\n");
        return -1;
    }

    if (nbufs == 0)
        nbufs = sync_->nbufs;

    /* Offsets recomputed with the real nbufs (connect passes 0): both
       processes must agree on the layout of the creator's segment. */
    off_shmkey = align_up(sizeof(ipcsync_t) + nbufs, alignof(key_t));

    // count_ points right after the ipcsync_t in shared memory
    count_ = reinterpret_cast<char*>(sync_ + 1);

    // shmkey_ points at the first key_t-aligned slot after count_
    shmkey_ = reinterpret_cast<key_t*>(align_up(reinterpret_cast<size_t>(count_ + nbufs),
                                                alignof(key_t)));

#ifdef HAVE_CUDA
    // cuda_handles_ points right after shmkey_ (aligned to the handle type)
    cuda_handles_ = reinterpret_cast<cudaIpcMemHandle_t*>(
        align_up(reinterpret_cast<size_t>(shmkey_ + nbufs),
                 alignof(cudaIpcMemHandle_t)));
    // meta_ follows the CUDA handles, 8-byte aligned
    meta_ = reinterpret_cast<ipcbufmeta_t*>(align_up(
        reinterpret_cast<size_t>(cuda_handles_ + nbufs), alignof(ipcbufmeta_t)));
#else
    // meta_ follows the shm keys, 8-byte aligned
    meta_ = reinterpret_cast<ipcbufmeta_t*>(align_up(
        reinterpret_cast<size_t>(shmkey_ + nbufs), alignof(ipcbufmeta_t)));
#endif

#ifdef _DEBUG
    fprintf(stderr,
            "SYNC=%p COUNT=%p\n",
            static_cast<void*>(sync_),
            static_cast<void*>(count_));
#endif

    state_ = State::DISCONNECTED;
    viewbuf_ = 0;

    return 0;
}

/* ====================================================================
   Internal: buf_get — acquire semaphores and attach to buffers
   ==================================================================== */

int IpcBuf::buf_get(int flag, int n_readers)
{
    int retval = 0;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get: semkey_connect=0x%x shmkey=0x%x\n",
            sync_->semkey_connect,
            shmkey_[0]);
#endif

    // Shared memory connection semaphores
    semid_connect_ = semget(sync_->semkey_connect, JUESMBUF_CONN_NSEM, flag);
    if (semid_connect_ < 0) {
        fprintf(stderr,
                "ipcbuf_get: semget(0x%x, %d, 0x%x): %s\n",
                sync_->semkey_connect,
                JUESMBUF_CONN_NSEM,
                flag,
                strerror(errno));
        retval = -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_get: semid=%d\n", semid_connect_);
#endif

    // Shared memory data semaphores — entries are -1 until allocated so
    // teardown_resources() can skip what was never created.
    semid_data_.assign(sync_->n_readers, -1);
    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
        semid_data_[iread] = semget(sync_->semkey_data[iread], JUESMBUF_DATA_NSEM, flag);
        if (semid_data_[iread] < 0) {
            fprintf(stderr,
                    "ipcbuf_get: semget(0x%x, %d, 0x%x): %s\n",
                    sync_->semkey_data[iread],
                    JUESMBUF_DATA_NSEM,
                    flag,
                    strerror(errno));
            retval = -1;
        }
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get: semid_data[%ld]=%d\n", iread, semid_data_[iread]);
#endif
    }

    // Same sentinel convention for the per-buffer vectors.
    buffer_.assign(sync_->nbufs, nullptr);
    shm_addr_.assign(sync_->nbufs, nullptr);
    shmid_.assign(sync_->nbufs, -1);

    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (sync_->on_device_id >= 0) {
            // Use the pre-allocated handle slot in sync shm — no separate
            // shmget/shmat for the handle exchange.
            buffer_[ibuf] = static_cast<char*>(ipc_alloc_cuda_from_handle(
                &cuda_handles_[ibuf], sync_->bufsz, flag, sync_->on_device_id));
            // CUDA path: no separate shm segment, mark as unused
            shmid_[ibuf] = -1;
            shm_addr_[ibuf] = nullptr;
        } else
#endif
        {
            buffer_[ibuf] = static_cast<char*>(
                ipc_alloc(shmkey_[ibuf], sync_->bufsz, flag, &shmid_[ibuf]));
            shm_addr_[ibuf] = buffer_[ibuf];

            /* Best-effort THP: when transparent huge pages for shmem are
               enabled (shmem_enabled=advise), this lets the kernel back
               large buffers with 2 MiB pages — fewer TLB misses on 64 MiB+
               buffers. Silently ignored on kernels without shmem THP or
               when explicit huge pages (-u) are already in use. */
#ifdef MADV_HUGEPAGE
            madvise(buffer_[ibuf], sync_->bufsz, MADV_HUGEPAGE);
#endif
        }
        if (buffer_[ibuf] == nullptr) {
            fprintf(
                stderr, "ipcbuf_get: ipc_alloc buffer[%ld] %s\n", ibuf, strerror(errno));
            retval = -1;
            break;
        }
    }

    return retval;
}

/* ====================================================================
   Lifetime: create
   ==================================================================== */

int IpcBuf::create(key_t key,
                   uint64_t nbufs,
                   uint64_t bufsz,
                   unsigned num_readers,
                   int device_id,
                   int shm_flags)
{
    int flag = IPCUTIL_PERM | IPC_CREAT | IPC_EXCL | shm_flags;
    int retval = 0;

    /* Validate before allocating anything: num_readers is used to index
       semkey_data[JUESMBUF_READERS] downstream, so anything above the
       array bound (or zero) must be rejected here, not tripped over in
       buf_get. */
    if (nbufs == 0) {
        fprintf(stderr, "ipcbuf_create: nbufs must be >= 1\n");
        return -1;
    }
    if (bufsz == 0) {
        fprintf(stderr, "ipcbuf_create: bufsz must be > 0\n");
        return -1;
    }
    if (num_readers == 0 || num_readers > JUESMBUF_READERS) {
        fprintf(stderr,
                "ipcbuf_create: num_readers must be in [1, %d]\n",
                JUESMBUF_READERS);
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_create: key=%d nbufs=%ld bufsz=%ld n_readers=%d\n",
            key,
            nbufs,
            bufsz,
            num_readers);
#endif

    retval = sync_get(key, nbufs, flag);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: ipcsync_get error\n");
        return -1;
    }

    sync_->nbufs = nbufs;
    sync_->bufsz = bufsz;
    sync_->n_readers = num_readers;
#ifdef HAVE_CUDA
    sync_->on_device_id = device_id;
#else
    (void)device_id;
    sync_->on_device_id = -1;
#endif

    for (uint64_t ibuf = 0; ibuf < JUESMBUF_XFERS; ibuf++) {
        sync_->s_buf[ibuf] = 0;
        sync_->s_byte[ibuf] = 0;
        sync_->e_buf[ibuf] = 0;
        sync_->e_byte[ibuf] = 0;
        sync_->eod[ibuf] = 1;
    }

    // Set semkey for access control to shared memory
    key += JUE_KEY_INCREMENT;
    sync_->semkey_connect = key;

    // Set semkey layout: connect sem at key+1*inc, reader sems at
    // key+2*inc .. key+(1+JUESMBUF_READERS)*inc, one shm segment per ring
    // buffer above that — all derived from a single base key (ipcutil.h).
    for (uint64_t iread = 0; iread < JUESMBUF_READERS; ++iread) {
        key += JUE_KEY_INCREMENT;
        sync_->semkey_data[iread] = (key_t) ((uint32_t) key);
    }

    for (uint64_t ibuf = 0; ibuf < nbufs; ++ibuf) {
        count_[ibuf] = 0;
        key += JUE_KEY_INCREMENT;
        shmkey_[ibuf] = key;
    }

    sync_->w_notify = 0;

    sync_->w_buf_curr = 0;
    sync_->w_buf_next = 0;
    sync_->w_xfer = 0;
    sync_->w_state = static_cast<int>(State::DISCONNECTED);

    for (uint64_t iread = 0; iread < JUESMBUF_READERS; ++iread) {
        sync_->reader[iread].r_buf = 0;
        sync_->reader[iread].r_xfer = 0;
        sync_->reader[iread].r_state = static_cast<int>(State::DISCONNECTED);
        sync_->reader[iread].clear = 0;
    }

    /* Format identity goes in last: a connector that attaches mid-create
       sees magic 0 on an otherwise zeroed segment and fails cleanly
       instead of trusting half-initialised geometry. */
    sync_->layout_version = JUESMBUF_LAYOUT_VERSION;
    sync_->magic = JUESMBUF_MAGIC;

    buffer_ = {};
    viewbuf_ = 0;
    xfer_ = 0;
    soclock_buf_ = 0;
    iread_ = -1;

    retval = buf_get(flag, static_cast<int>(num_readers));
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: ipcbuf_get error\n");
        teardown_resources();
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_create: syncid=%d semid=%d\n", syncid_, semid_connect_);
#endif

    // Ready to be locked by writer and reader processes
    retval = ipc_semop(semid_connect_, JUESMBUF_WRITE_SEM, 1, 0);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: error incrementing WRITE\n");
        teardown_resources();
        return -1;
    }

    retval = ipc_semop(
        semid_connect_, JUESMBUF_READ_SEM, static_cast<short>(sync_->n_readers), 0);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: error incrementing READ\n");
        teardown_resources();
        return -1;
    }

    // Ready for writer to decrement when it needs to set SOD/EOD
    for (uint64_t iread = 0; iread < num_readers; ++iread) {
        retval = ipc_semop(semid_data_[iread], JUESMBUF_SODACK_SEM, JUESMBUF_XFERS, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing SODACK for reader %ld\n",
                    iread);
            teardown_resources();
            return -1;
        }

        retval = ipc_semop(semid_data_[iread], JUESMBUF_EODACK_SEM, JUESMBUF_XFERS, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing EODACK for reader %ld\n",
                    iread);
            teardown_resources();
            return -1;
        }

        retval = ipc_semop(semid_data_[iread], JUESMBUF_READER_CONN_SEM, 1, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing READER_CONN for reader %ld\n",
                    iread);
            teardown_resources();
            return -1;
        }
    }

    state_ = State::VIEWER;
    return 0;
}

/* ====================================================================
   Lifetime: connect
   ==================================================================== */

int IpcBuf::connect(key_t key)
{
    int flag = IPCUTIL_PERM;
    int retval = 0;

    retval = sync_get(key, 0, flag);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_connect: ipcsync_get error\n");
        return -1;
    }

    /* Layout check BEFORE anything else touches the segment: a ring
       created by an older library has a different binary layout, and
       trusting its fields would be undefined behaviour. The identity is
       written last by create(), so magic 0 means "not a jue ring" or
       "create still in progress". */
    if (sync_->magic != JUESMBUF_MAGIC ||
        sync_->layout_version != JUESMBUF_LAYOUT_VERSION) {
        fprintf(stderr,
                "ipcbuf_connect: key 0x%x is not a compatible jue ring "
                "(magic=0x%x, layout v%u; need magic=0x%x, layout v%d) — "
                "destroy and recreate it (dada_cleanup)\n",
                key,
                sync_->magic,
                sync_->layout_version,
                JUESMBUF_MAGIC,
                JUESMBUF_LAYOUT_VERSION);
        shmdt(sync_);
        sync_ = nullptr;
        count_ = nullptr;
        shmkey_ = nullptr;
        meta_ = nullptr;
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_connect: key=0x%x nbufs=%ld bufsz=%ld\n",
            key,
            sync_->nbufs,
            sync_->bufsz);
#endif

    buffer_.clear();

    // We are connecting, so do not create
    retval = buf_get(flag, -1);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_connect: ipcbuf_get error\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(
        stderr, "ipcbuf_connect: syncid=%d semid_connect=%d\n", syncid_, semid_connect_);
#endif

    state_ = State::VIEWER;
    return 0;
}

/* ====================================================================
   Lifetime: disconnect
   ==================================================================== */

int IpcBuf::disconnect()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_disconnect: iread=%d\n", iread_);
#endif

    if (state_ == State::DISCONNECTED) {
        return 0; // already disconnected
    }

    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (sync_->on_device_id >= 0) {
            if (buffer_[ibuf]) {
                // Close the CUDA IPC handle (reader side)
                if (ipc_disconnect_cuda(buffer_[ibuf]) < 0) {
                    fprintf(stderr, "ipc_disconnect_cuda failed on buffer[%lu]\n", ibuf);
                }
                // No shmdt needed — the cudaIpcMemHandle_t is embedded in
                // sync shm (detached below with sync_).
            }
        } else
#endif
        {
            if (buffer_[ibuf] && shmdt(buffer_[ibuf]) < 0)
                perror("ipcbuf_disconnect: shmdt(buffer)");
        }
    }

    buffer_.clear();
    shm_addr_.clear();
    shmid_.clear();
    semid_data_.clear();

    if (sync_ && shmdt(sync_) < 0)
        perror("ipcbuf_disconnect: shmdt(sync)");

    sync_ = nullptr;
    meta_ = nullptr;

    state_ = State::DISCONNECTED;
    iread_ = -1;

    return 0;
}

/* ====================================================================
   Lifetime: teardown_resources / destroy
   ==================================================================== */

void IpcBuf::teardown_resources()
{
    if (sync_) {
        for (size_t iread = 0; iread < semid_data_.size(); ++iread) {
            if (semid_data_[iread] > -1 && semctl(semid_data_[iread], 0, IPC_RMID) < 0)
                perror("ipcbuf_teardown: semctl");
            semid_data_[iread] = -1;
        }

        // The connect semaphore is acquired by buf_get in both the create
        // and connect paths. Removing the per-reader sets above but not this
        // one leaks it across destroys, so recreating the same key then
        // fails with EEXIST.
        if (semid_connect_ > -1 && semctl(semid_connect_, 0, IPC_RMID) < 0)
            perror("ipcbuf_teardown: connect semctl");
        semid_connect_ = -1;

        for (uint64_t ibuf = 0; ibuf < sync_->nbufs && ibuf < buffer_.size(); ++ibuf) {
#ifdef _DEBUG
            fprintf(stderr, "ipcbuf_teardown: id[%ld]=%x\n", ibuf, shmid_[ibuf]);
#endif

#ifdef HAVE_CUDA
            if (sync_->on_device_id >= 0) {
                // Free the CUDA memory allocation on device
                if (buffer_[ibuf])
                    ipc_dealloc_cuda(buffer_[ibuf], sync_->on_device_id);
                // No shmdt or shmctl needed — the cudaIpcMemHandle_t is
                // embedded in the sync shm (cleaned up below).
            } else
#endif
            {
                // Detach from the shared memory segment
                if (buffer_[ibuf] && shmdt(buffer_[ibuf]) < 0)
                    perror("ipcbuf_teardown: shmdt(buffer)");
            }

            // Only destroy shm segments for CPU buffers; CUDA buffers have
            // shmid_ = -1
            if (ibuf < shmid_.size() && shmid_[ibuf] > -1 &&
                shmctl(shmid_[ibuf], IPC_RMID, nullptr) < 0)
                perror("ipcbuf_teardown: buf shmctl");
        }

        if (shmdt(sync_) < 0)
            perror("ipcbuf_teardown: shmdt(sync)");
        if (syncid_ > -1 && shmctl(syncid_, IPC_RMID, nullptr) < 0)
            perror("ipcbuf_teardown: sync shmctl");
    }

    sync_ = nullptr;
    syncid_ = -1;
    count_ = nullptr;
    shmkey_ = nullptr;
    meta_ = nullptr;
#ifdef HAVE_CUDA
    cuda_handles_ = nullptr;
#endif

    semid_data_.clear();
    shmid_.clear();
    buffer_.clear();
    shm_addr_.clear();

    state_ = State::DISCONNECTED;
    iread_ = -1;
}

int IpcBuf::destroy()
{
    if (state_ == State::DISCONNECTED) {
        fprintf(stderr, "ipcbuf_destroy: not connected\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_destroy: semid_connect=%d\n", semid_connect_);
#endif

    teardown_resources();

    return 0;
}

/* ====================================================================
   Writer: lock_write
   ==================================================================== */

int IpcBuf::lock_write()
{
#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_lock_write: state=%s\n", state_name(state_));
#endif

    if (state_ != State::VIEWER) {
        fprintf(stderr, "ipcbuf_lock_write: not connected\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_lock_write: decrement WRITE=%d addr=%p\n",
            semctl(semid_connect_, JUESMBUF_WRITE_SEM, GETVAL),
            static_cast<const void*>(this));
#endif

    // Decrement the write semaphore (only one can)
    if (ipc_semop(semid_connect_, JUESMBUF_WRITE_SEM, -1, SEM_UNDO) < 0) {
        fprintf(stderr, "ipcbuf_lock_write: error decrement WRITE\n");
        return -1;
    }

    if (sync_->w_state == static_cast<int>(State::DISCONNECTED)) {
        state_ = State::WCHANGE;
    } else {
        state_ = State::WRITING;
    }

    sync_->w_state = static_cast<int>(state_);
    xfer_ = sync_->w_xfer % JUESMBUF_XFERS;

    return 0;
}

/* ====================================================================
   Writer: unlock_write
   ==================================================================== */

int IpcBuf::unlock_write()
{
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_unlock_write: state != WRITER\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_unlock_write: increment WRITE=%d\n",
            semctl(semid_connect_, JUESMBUF_WRITE_SEM, GETVAL));
#endif

    if (ipc_semop(semid_connect_, JUESMBUF_WRITE_SEM, 1, SEM_UNDO) < 0) {
        fprintf(stderr, "ipcbuf_unlock_write: error increment WRITE\n");
        return -1;
    }

    state_ = State::VIEWER;
    sync_->w_state = static_cast<int>(State::DISCONNECTED);

    return 0;
}

/* ====================================================================
   Writer: disable_sod
   ==================================================================== */

int IpcBuf::disable_sod()
{
    if (state_ != State::WCHANGE) {
        fprintf(stderr, "ipcbuf_disable_sod: not able to change writing state\n");
        return -1;
    }

    state_ = State::WRITER;
    sync_->w_state = static_cast<int>(State::WRITER);

    return 0;
}

/* ====================================================================
   Writer: enable_eod
   ==================================================================== */

int IpcBuf::enable_eod()
{
    if (state_ != State::WRITING) {
        fprintf(stderr, "ipcbuf_enable_eod: not writing\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_enable_eod: setting state=WCHANGE\n");
#endif

    state_ = State::WCHANGE;
    sync_->w_state = static_cast<int>(State::WCHANGE);

    return 0;
}

/* ====================================================================
   Writer: sod_minbuf
   ==================================================================== */

uint64_t IpcBuf::get_sod_minbuf() const
{
    /* Since we may have multiple transfers, the minimum sod will be relative
       to the first buffer we clocked data onto */
    uint64_t new_bufs_written = sync_->w_buf_next - soclock_buf_;

    if (new_bufs_written < sync_->nbufs)
        return soclock_buf_;
    else
        return sync_->w_buf_next - sync_->nbufs + 1;
}

/* ====================================================================
   Writer: enable_sod
   ==================================================================== */

int IpcBuf::enable_sod(uint64_t start_buf, uint64_t start_byte)
{
    uint64_t ibuf = 0;

    /* Must be the designated writer, but not writing */
    if (state_ != State::WRITER && state_ != State::WCHANGE) {
        fprintf(
            stderr, "ipcbuf_enable_sod: not writer state=%d\n", static_cast<int>(state_));
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_enable_sod: start buf=%ld w_buf_curr=%ld w_buf_next=%ld\n",
            start_buf,
            sync_->w_buf_curr,
            sync_->w_buf_next);
#endif

    /* start_buf must be <= w_buf_next */
    if (start_buf > sync_->w_buf_next) {
        fprintf(stderr,
                "ipcbuf_enable_sod: start_buf=%ld > w_buf_next=%ld\n",
                start_buf,
                sync_->w_buf_next);
        return -1;
    }

    if (start_buf < get_sod_minbuf()) {
        fprintf(stderr,
                "ipcbuf_enable_sod: start_buf=%ld < start_min=%ld\n",
                start_buf,
                get_sod_minbuf());
        return -1;
    }

    /* start_byte must be <= bufsz */
    if (start_byte > sync_->bufsz) {
        fprintf(stderr,
                "ipcbuf_enable_sod: start_byte=%ld > bufsz=%ld\n",
                start_byte,
                sync_->bufsz);
        return -1;
    }

    for (uint64_t iread = 0; iread < sync_->n_readers; iread++) {
        /* Only attached readers acknowledge SOD; an absent reader would
           drain its SODACK budget without ever answering. */
        if (!reader_connected(semid_data_[iread]))
            continue;
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_enable_sod: decrement SODACK[%ld]=%d\n",
                iread,
                semctl(semid_data_[iread], JUESMBUF_SODACK_SEM, GETVAL));
#endif
        if (ipc_semop(semid_data_[iread], JUESMBUF_SODACK_SEM, -1, 0) < 0) {
            fprintf(stderr, "ipcbuf_enable_sod: error decrement SODACK[%ld]\n", iread);
            return -1;
        }
    }

    xfer_ = sync_->w_xfer % JUESMBUF_XFERS;

    sync_->s_buf[xfer_] = start_buf;
    sync_->s_byte[xfer_] = start_byte;

    /* enable_sod declares the start of stream xfer_: retire any EOD
       state left over under this index — the create-time eod[]=1
       initialisation, or the flag raised by the stream that used this
       index eight generations ago. The old w_buf_curr==0 condition
       kept eod set for every xfer >= 1, so a reader joining stream k
       saw the stale flag with a stale e_buf and stopped (RSTOP) before
       any data of the new stream arrived. Readers still consuming an
       EARLIER stream are indexed by their own r_xfer and do not read
       this flag; a genuine index collision only occurs at the mod-8
       wrap, where the old condition offered no protection either. */
    sync_->eod[xfer_] = 0;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_enable_sod: xfer=%ld start buf=%ld byte=%ld\n",
            sync_->w_xfer,
            sync_->s_buf[xfer_],
            sync_->s_byte[xfer_]);
    fprintf(stderr,
            "ipcbuf_enable_sod: w_buf_curr=%ld w_buf_next=%ld\n",
            sync_->w_buf_curr,
            sync_->w_buf_next);
#endif

    for (uint64_t ibufs = sync_->s_buf[xfer_]; ibufs < sync_->w_buf_curr; ++ibufs) {
        ibuf = ibufs % sync_->nbufs;
        count_[ibuf]++;
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_enable_sod: count[%ld]=%u\n", ibuf, count_[ibuf]);
#endif
    }

    uint64_t new_bufs = sync_->w_buf_curr - sync_->s_buf[xfer_];

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_enable_sod: new_bufs=%ld\n", new_bufs);
#endif

    state_ = State::WRITING;
    sync_->w_state = static_cast<int>(State::WRITING);

    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_enable_sod: increment reader[%ld].full=%d by %ld\n",
                iread,
                __atomic_load_n(&sync_->reader[iread].full, __ATOMIC_SEQ_CST),
                new_bufs);
#endif
        if (new_bufs)
            atomic_wake_add(&sync_->reader[iread].full, static_cast<int>(new_bufs));
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_enable_sod: done\n");
#endif

    return 0;
}

/* ====================================================================
   Writer: get_next_write
   ==================================================================== */

char* IpcBuf::get_next_write()
{
    interrupted_ = false;

    /* Must be the designated writer */
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_get_next_write: process is not writer\n");
        return nullptr;
    }

    // Changing from WRITER to WRITING
    if (state_ == State::WCHANGE) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_get_next_write: WCHANGE->WRITING enable_sod w_buf=%ld\n",
                sync_->w_buf_curr);
#endif
        if (enable_sod(sync_->w_buf_curr, 0) < 0) {
            fprintf(stderr, "ipcbuf_get_next_write: ipcbuf_enable_sod error\n");
            return nullptr;
        }
    }

    /* Get the buffer number of the next empty buffer to write */
    uint64_t ibuf = sync_->w_buf_next % sync_->nbufs;

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_get_next_write: ibuf=%ld\n", ibuf);
    fprintf(stderr, "ipcbuf_get_next_write: count[%ld]=%d\n", ibuf, count_[ibuf]);
#endif

    /* Block until the slot is reclaimable (all connected readers have
       cleared it). */
    if (!wait_for_clear(ibuf)) {
        interrupted_ = true;
        fprintf(stderr, "ipcbuf_get_next_write: interrupted\n");
        return nullptr;
    }

    /* Increment the next write buffer count */
#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_get_next_write: incrementing sync->w_buf_next\n");
#endif
    sync_->w_buf_next++;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_write: returning %p\n",
            static_cast<void*>(buffer_[ibuf]));
#endif
    return buffer_[ibuf];
}

/* ====================================================================
   Writer: zero_next_write
   ==================================================================== */

int IpcBuf::zero_next_write()
{
    interrupted_ = false;

    /* Must be the designated writer */
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_zero_next_write: process is not writer\n");
        return -1;
    }

    // Get the next buffer to be written
    uint64_t next_buf = (sync_->w_buf_next) % sync_->nbufs;

    /* Wait for the slot to be reclaimable using the same protocol as
       get_next_write, so zeroing never deadlocks on a fresh ring with
       no reader attached (count_[slot] == 0 => zero immediately). */
    if (!wait_for_clear(next_buf)) {
        interrupted_ = true;
        fprintf(stderr, "ipcbuf_zero_next_write: interrupted\n");
        return -1;
    }

#ifdef HAVE_CUDA
    if (sync_->on_device_id >= 0) {
        ipc_zero_buffer_cuda(buffer_[next_buf], sync_->bufsz);
    } else
#endif
    {
        bzero(buffer_[next_buf], sync_->bufsz);
    }

    return 0;
}

/* ====================================================================
   Writer: mark_filled
   ==================================================================== */

int IpcBuf::mark_filled(uint64_t nbytes)
{
#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_mark_filled(%lu) w_buf_curr=%lu w_buf_next=%lu state=%s\n",
            nbytes,
            sync_->w_buf_curr,
            sync_->w_buf_next,
            state_name(state_));
#endif

    /* Must be the designated writer */
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_mark_filled: process is not writer\n");
        return -1;
    }

    // Increment the buffers written semaphore only if WRITER
    if (state_ == State::WRITER) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_mark_filled: incrementing sync->w_buf_curr=%lu\n",
                sync_->w_buf_curr);
#endif
        sync_->w_buf_curr++;
        atomic_wake_add(&sync_->w_notify, 1);
        return 0;
    }

    // End of a transfer, mark end of data on this transfer
    if (state_ == State::WCHANGE || nbytes < sync_->bufsz) {
#ifdef _DEBUG
        if (state_ == State::WCHANGE)
            fprintf(
                stderr, "ipcbuf_mark_filled: end xfer #%ld->%ld\n", sync_->w_xfer, xfer_);
#endif

        for (unsigned iread = 0; iread < sync_->n_readers; ++iread) {
            /* Only readers that are attached AND actively reading this
               transfer will ever acknowledge. Charging a connected but
               pre-SOD reader would drain its EODACK budget for a
               descriptor it can never consume — the leak surfaces later
               as a writer blocked forever in the EODACK semop below. */
            if (!reader_connected(semid_data_[iread]))
                continue;
            if (sync_->reader[iread].r_state != static_cast<int>(State::READING))
                continue;
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_mark_filled: decrement EODACK=%d\n",
                    semctl(semid_data_[iread], JUESMBUF_EODACK_SEM, GETVAL));
#endif
            if (ipc_semop(semid_data_[iread], JUESMBUF_EODACK_SEM, -1, 0) < 0) {
                fprintf(stderr, "ipcbuf_mark_filled: error decrementing EODACK\n");
                return -1;
            }
        }

        sync_->e_buf[xfer_] = sync_->w_buf_curr;
        sync_->e_byte[xfer_] = nbytes;
        sync_->eod[xfer_] = 1;

#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_mark_filled: end buf=%ld byte=%ld\n",
                sync_->e_buf[xfer_],
                sync_->e_byte[xfer_]);
#endif

        sync_->w_xfer++;
        xfer_ = sync_->w_xfer % JUESMBUF_XFERS;

        state_ = State::WRITER;
        sync_->w_state = static_cast<int>(State::WRITER);

        // Corner case where EOD occurred on first byte of the block
        if (0 == nbytes) {
            // Open the next write buffer which will be immediately closed
            get_next_write();
        }
    }

    uint64_t ibuf = sync_->w_buf_curr % sync_->nbufs;

    count_[ibuf]++;
    sync_->w_buf_curr++;
    atomic_wake_add(&sync_->w_notify, 1);

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_mark_filled: count[%ld]=%u w_buf_curr=%ld\n",
            ibuf,
            count_[ibuf],
            sync_->w_buf_curr);
#endif

    for (unsigned iread = 0; iread < sync_->n_readers; ++iread) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_mark_filled: increment reader[%d].full=%d\n",
                iread,
                __atomic_load_n(&sync_->reader[iread].full, __ATOMIC_SEQ_CST));
#endif
        /* Unconditional on purpose: reader[i].full must stay equal to
           (w_buf_curr - reader[i].r_buf) so a reader attaching mid-stream
           still lines up with the buffer indices. A permanently absent
           reader's counter simply wraps (nobody reads it). */
        atomic_wake_add(&sync_->reader[iread].full, 1);
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_mark_filled DONE w_buf_curr=%lu w_buf_next=%lu\n",
            sync_->w_buf_curr,
            sync_->w_buf_next);
#endif

    return 0;
}

/* ====================================================================
   Writer: wait_for_clear — block until a buffer slot is reclaimable
   ==================================================================== */

bool IpcBuf::wait_for_clear(uint64_t ibuf)
{
    while (count_[ibuf]) {
        if (interrupt_raised(interrupt_))
            return false;

        bool saw_connected = false;
        bool progressed = false;

        /* Try to take one "cleared" ticket from EVERY configured reader,
           connected or not: a reader that disconnected (or crashed) with
           tickets still pending leaves them stranded in its counter, and
           the writer's slot ledger must retire them or a later writer
           generation stalls on an inherited ledger it can never settle.
           take_clear_ticket already handles both cases — it CAS-takes a
           stranded ticket immediately, and parks only while the reader
           is actually connected (empty counter + gone reader returns
           false at once). */
        /* With DropPolicy::LAGGING, a reader whose lag has reached the
           threshold is skipped for this slot: it cannot clear before the
           ring wraps onto it, so parking on its ticket would only stall
           the pipeline. The reader notices the skip on its next
           get_next_read (re-anchor + was_dropped()). */
        for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
            int semid = semid_data_[iread];
            if (reader_connected(semid))
                saw_connected = true;
            if (drop_policy_ == DropPolicy::LAGGING) {
                uint64_t max_lag = drop_max_lag_ ? drop_max_lag_ : sync_->nbufs;
                if (lag_blocks(static_cast<int>(iread)) >= max_lag)
                    continue;
            }
            if (take_clear_ticket(&sync_->reader[iread].clear,
                                  semid,
                                  interrupt_,
                                  &sync_->reader[iread].r_state))
                progressed = true;
        }

        /* take_clear_ticket also returns false on interrupt — check
           before treating it as "reader vanished". */
        if (interrupt_raised(interrupt_))
            return false;

        if (progressed) {
            count_[ibuf]--;
        } else if (!saw_connected) {
            /* Nobody is attached at all: apply backpressure — wait for
               a reader to connect rather than overwrite data nobody
               has consumed. */
            if (!wait_for_any_reader_connected(semid_data_, semid_connect_, interrupt_))
                return false;
        } else {
            /* Readers are attached but none can clear this slot: they
               either vanished while we waited (crash or unlock) or are
               attached-but-finished (RSTOP — the stream they were
               consuming has ended). The transfer's only real consumers
               are gone either way — reclaim the slot rather than stall
               the whole pipeline behind a reader that can never
               answer. */
            count_[ibuf]--;
        }
    }
    return true;
}

/* ====================================================================
   Writer: tell_write
   ==================================================================== */

int64_t IpcBuf::tell_write() const
{
    if (eod())
        return -1;

    if (!is_writer())
        return -1;

    return static_cast<int64_t>(tell(sync_->w_buf_curr));
}

/* ====================================================================
   State queries
   ==================================================================== */

bool IpcBuf::is_writer() const
{
    return state_ == State::WRITER || state_ == State::WCHANGE ||
           state_ == State::WRITING;
}

bool IpcBuf::is_writing() const { return state_ == State::WRITING; }

bool IpcBuf::is_wchange() const { return state_ == State::WCHANGE; }

bool IpcBuf::is_reader() const
{
    return state_ == State::READER || state_ == State::READING || state_ == State::RSTOP;
}

bool IpcBuf::sod() const
{
    // SOD is active when we are past the Reader state
    return state_ == State::READING || state_ == State::RSTOP;
}

bool IpcBuf::eod() const { return state_ == State::RSTOP || state_ == State::VSTOP; }

/* ====================================================================
   Property accessors
   ==================================================================== */

uint64_t IpcBuf::get_nbufs() const { return sync_->nbufs; }
uint64_t IpcBuf::get_bufsz() const { return sync_->bufsz; }
int IpcBuf::get_device_id() const { return sync_->on_device_id; }
unsigned IpcBuf::get_nreaders() const { return sync_->n_readers; }

uint64_t IpcBuf::get_write_count() const { return sync_->w_buf_curr; }

uint64_t IpcBuf::get_write_index() const { return sync_->w_buf_curr % sync_->nbufs; }

uint64_t IpcBuf::get_write_byte_xfer() const { return sync_->s_byte[xfer_]; }

uint64_t IpcBuf::get_write_count_xfer() const { return sync_->w_xfer; }

uint64_t IpcBuf::get_read_count() const { return sync_->reader[0].r_buf; }

uint64_t IpcBuf::get_read_count_iread(unsigned iread) const
{
    return sync_->reader[iread].r_buf;
}

uint64_t IpcBuf::get_read_index() const { return sync_->reader[0].r_buf % sync_->nbufs; }

uint64_t IpcBuf::get_nclear() const
{
    if (iread_ >= 0)
        return get_nclear_iread(iread_);
    return get_nclear_iread(0);
}

uint64_t IpcBuf::get_nclear_iread(int iread) const
{
    return static_cast<uint64_t>(
        __atomic_load_n(&sync_->reader[iread].clear, __ATOMIC_SEQ_CST));
}

uint64_t IpcBuf::get_nfull() const
{
    if (iread_ >= 0)
        return get_nfull_iread(iread_);
    return get_nfull_iread(0);
}

uint64_t IpcBuf::get_nfull_iread(int iread) const
{
    return static_cast<uint64_t>(
        __atomic_load_n(&sync_->reader[iread].full, __ATOMIC_SEQ_CST));
}

uint64_t IpcBuf::get_sodack() const
{
    if (iread_ >= 0)
        return get_sodack_iread(iread_);
    return get_sodack_iread(0);
}

uint64_t IpcBuf::get_sodack_iread(int iread) const
{
    int val = semctl(semid_data_[iread], JUESMBUF_SODACK_SEM, GETVAL);
    if (val < 0)
        return 0; /* semctl failed (no connection): report as empty */
    return static_cast<uint64_t>(val);
}

uint64_t IpcBuf::get_eodack() const
{
    if (iread_ >= 0)
        return get_eodack_iread(iread_);
    return get_eodack_iread(0);
}

uint64_t IpcBuf::get_eodack_iread(int iread) const
{
    int val = semctl(semid_data_[iread], JUESMBUF_EODACK_SEM, GETVAL);
    if (val < 0)
        return 0; /* semctl failed (no connection): report as empty */
    return static_cast<uint64_t>(val);
}

int IpcBuf::get_reader_conn() const
{
    if (iread_ >= 0)
        return get_reader_conn_iread(iread_);
    return get_reader_conn_iread(0);
}

int IpcBuf::get_reader_conn_iread(int iread) const
{
    return semctl(semid_data_[iread], JUESMBUF_READER_CONN_SEM, GETVAL);
}

int IpcBuf::get_read_sem_count() const
{
    return semctl(semid_connect_, JUESMBUF_READ_SEM, GETVAL);
}

int IpcBuf::get_write_sem_count() const
{
    return semctl(semid_connect_, JUESMBUF_WRITE_SEM, GETVAL);
}

/* ====================================================================
   Memory management
   ==================================================================== */

int IpcBuf::lock_buffers()
{
    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (sync_->on_device_id >= 0) {
            // GPU data buffers can't be shmctl(SHM_LOCK)'d.
            // Instead lock the sync shm (which now holds the handles).
            // Handles are read once during connection; locking prevents
            // them from being swapped out and causing page faults later.
            if (shmctl(syncid_, SHM_LOCK, nullptr) < 0) {
                perror("ipcbuf_lock: shmctl(SHM_LOCK)");
                return -1;
            }
            // Lock once, skip the rest
            break;
        } else
#endif
        {
            if (shmid_[ibuf] > -1 && shmctl(shmid_[ibuf], SHM_LOCK, nullptr) < 0) {
                perror("ipcbuf_lock: shmctl(SHM_LOCK)");
                return -1;
            }
        }
    }
    return 0;
}

int IpcBuf::unlock_buffers()
{
#ifdef HAVE_CUDA
    if (sync_->on_device_id >= 0) {
        if (shmctl(syncid_, SHM_UNLOCK, nullptr) < 0) {
            perror("ipcbuf_unlock: shmctl(SHM_UNLOCK)");
            return -1;
        }
        return 0;
    }
#endif
    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
        if (shmid_[ibuf] > -1 && shmctl(shmid_[ibuf], SHM_UNLOCK, nullptr) < 0) {
            perror("ipcbuf_unlock: shmctl(SHM_UNLOCK)");
            return -1;
        }
    }
    return 0;
}

int IpcBuf::page_buffers()
{
    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (sync_->on_device_id >= 0) {
            ipc_zero_buffer_cuda(buffer_[ibuf], sync_->bufsz);
        } else
#endif
        {
            bzero(buffer_[ibuf], sync_->bufsz);
        }
    }
    return 0;
}

/* ====================================================================
   Reset
   ==================================================================== */

int IpcBuf::reset()
{
    /* A reader closing its stream must not touch ring-global state:
       reset() was written for a single-reader world — it stamps a
       stream-wide EOD at the writer's position and drags every reader's
       r_buf/r_xfer there. With multiple readers, the first one to close
       rewound all the others (seen with dada_speed -r 8: a still-draining
       reader re-delivered its previous block and lost the next one).
       Readers therefore keep their hands off the shared state entirely;
       end_reading/disconnect handle the shared-side teardown. Writers and
       admin callers (hard_reset) keep the global behaviour. */
    if (is_reader())
        return 0;

    sync_->w_buf_next = sync_->w_buf_curr;
    sync_->e_buf[xfer_] = sync_->w_buf_curr;
    sync_->e_byte[xfer_] = sync_->bufsz;
    sync_->eod[xfer_] = 1;

    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
        sync_->reader[iread].r_xfer = sync_->w_xfer;
        sync_->reader[iread].r_buf = sync_->w_buf_curr;
    }

    return 0;
}

int IpcBuf::hard_reset()
{
    sync_->w_buf_curr = 0;
    sync_->w_buf_next = 0;
    sync_->w_xfer = 0;

    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
        sync_->reader[iread].r_buf = 0;
        sync_->reader[iread].r_xfer = 0;
    }

    /* Also wipe the occupancy counters: leftover tickets from before
       the reset would otherwise gate the writer's next pass on clears
       that will never come (or let it reclaim live slots for free). */
    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf)
        count_[ibuf] = 0;

    /* And the per-buffer metadata slots: a stale seq/flags from before
       the reset would present pre-reset data to the next reader. */
    if (meta_)
        memset(meta_, 0, sync_->nbufs * sizeof(ipcbufmeta_t));

    for (uint64_t iread = 0; iread < JUESMBUF_READERS; ++iread) {
        __atomic_store_n(&sync_->reader[iread].full, 0, __ATOMIC_SEQ_CST);
        __atomic_store_n(&sync_->reader[iread].clear, 0, __ATOMIC_SEQ_CST);
    }

    /* A stale w_notify would make sleeping viewers futex-wait on a value
       that never re-occurs; re-zero so the counter tracks w_buf_curr. */
    __atomic_store_n(&sync_->w_notify, 0, __ATOMIC_SEQ_CST);

    for (uint64_t ibuf = 0; ibuf < JUESMBUF_XFERS; ibuf++) {
        sync_->s_buf[ibuf] = 0;
        sync_->s_byte[ibuf] = 0;
        sync_->e_buf[ibuf] = 0;
        sync_->e_byte[ibuf] = 0;
        sync_->eod[ibuf] = 1;
    }

    return reset();
}

uint64_t IpcBuf::set_soclock_buf()
{
    soclock_buf_ = sync_->w_buf_curr;
    return soclock_buf_;
}

/* ====================================================================
   Internal: tell
   ==================================================================== */

uint64_t IpcBuf::tell(uint64_t bufnum) const
{
#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_tell: bufnum=%lu xfer=%lu, s_buf=%lu s_byte=%lu\n",
            bufnum,
            xfer_,
            sync_->s_buf[xfer_],
            sync_->s_byte[xfer_]);
#endif

    if (bufnum <= sync_->s_buf[xfer_])
        return 0;

    bufnum -= sync_->s_buf[xfer_];

    return bufnum * sync_->bufsz - sync_->s_byte[xfer_];
}

/* ====================================================================
   Reader: lock_read
   ==================================================================== */

int IpcBuf::lock_read()
{
    if (state_ != State::VIEWER) {
        fprintf(stderr, "ipcbuf_lock_read: not connected\n");
        return -1;
    }

    if (iread_ != -1) {
        fprintf(stderr, "ipcbuf_lock_read: iread initialized unexpectedly\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_lock_read: decrement READ=%d\n",
            semctl(semid_connect_, JUESMBUF_READ_SEM, GETVAL));
#endif

    // Decrement the read semaphore
    if (ipc_semop(semid_connect_, JUESMBUF_READ_SEM, -1, SEM_UNDO) < 0) {
        fprintf(stderr, "ipcbuf_lock_read: error decrement READ\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_lock_read: reader status locked\n");
    fprintf(stderr, "ipcbuf_lock_read: iread=%d\n", iread_);
#endif

    // Order the readers based on xfer number — find the oldest
    uint64_t xfers_val[JUESMBUF_READERS];
    unsigned xfers_pos[JUESMBUF_READERS];
    for (unsigned ipos = 0; ipos < sync_->n_readers; ++ipos) {
        xfers_val[ipos] = UINT64_MAX;
        xfers_pos[ipos] = 0;
        for (unsigned iread = 0; iread < sync_->n_readers; ++iread) {
            if (sync_->reader[iread].r_buf < xfers_val[ipos]) {
                bool used = false;
                for (unsigned ipos2 = 0; ipos2 < ipos; ipos2++) {
                    if (xfers_pos[ipos2] == iread)
                        used = true;
                }
                if (!used) {
                    xfers_val[ipos] = sync_->reader[iread].r_buf;
                    xfers_pos[ipos] = iread;
                }
            }
        }
    }

    for (unsigned iread = 0; (iread_ == -1) && (iread < sync_->n_readers); ++iread) {
        unsigned oldest_iread = xfers_pos[iread];
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_lock_read: BEFORE decrement [%d] READER_CONN=%d\n",
                oldest_iread,
                semctl(semid_data_[oldest_iread], JUESMBUF_READER_CONN_SEM, GETVAL));
#endif
        // Try to decrement the reader connected semaphore for this reader
        if (ipc_semop(semid_data_[oldest_iread],
                      JUESMBUF_READER_CONN_SEM,
                      -1,
                      IPC_NOWAIT | SEM_UNDO) < 0) {
            if (errno == EAGAIN) {
#ifdef _DEBUG
                fprintf(
                    stderr, "ipcbuf_lock_read: skipping oldest_read=%d\n", oldest_iread);
#endif
            } else {
                fprintf(stderr, "ipcbuf_lock_read: error decrement READER_CONN\n");
                return -1;
            }
        } else {
            // We did decrement the READER_CONN, assign the iread
#ifdef _DEBUG
            fprintf(stderr, "ipcbuf_lock_read: assigning iread=%d\n", oldest_iread);
#endif
            iread_ = static_cast<int>(oldest_iread);
        }
    }

    if (iread_ == -1) {
        fprintf(stderr, "ipcbuf_lock_read: error could not find available read index\n");
        return -1;
    }

    // To facilitate a reader connecting to an XFER that already has SOD raised
#ifdef _DEBUG
    fprintf(
        stderr, "ipcbuf_lock_read: r_state=%d\n", iread_, sync_->reader[iread_].r_state);
#endif

    /* A claimed slot is a fresh incarnation of this reader index: the
       previous holder is gone (SEM_UNDO restored READER_CONN) and any
       state it left behind is stale. Always enter as READER so the
       first get_next_read goes through the SOD branch (re-anchor at the
       current stream's start, acknowledge SOD). Inheriting RSTOP or
       READING used to skip that branch entirely: no re-anchor, no xfer
       bookkeeping, and a silently drained SODACK budget. */
    state_ = State::READER;
    sync_->reader[iread_].r_state = static_cast<int>(state_);

    /* Join the writer's CURRENT stream — or, while the writer is between
       streams (last one closed, next one not yet SOD'd), the last
       COMPLETED stream: w_xfer has already been bumped past it, but the
       data in the backlog belongs to it and its s_buf/eod/e_buf are the
       only meaningful anchor; joining index w_xfer there would latch
       onto a slot whose state still holds stale create-time values.
       A slot idle for several streams (or never used) carries a stale
       r_xfer, and anchoring at s_buf[stale] would start reading an old
       stream's position. w_xfer==0 (virgin ring) keeps 0: the reader
       parks until the first SOD. */
    uint64_t join_xfer = sync_->w_xfer;
    if (sync_->w_state != static_cast<int>(State::WRITING) && join_xfer > 0)
        join_xfer--;
    sync_->reader[iread_].r_xfer = join_xfer;
    xfer_ = join_xfer % JUESMBUF_XFERS;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_lock_read: xfer=%ld start buf=%ld byte=%ld\n",
            sync_->reader[iread_].r_xfer,
            sync_->s_buf[xfer_],
            sync_->s_byte[xfer_]);
#endif

    return 0;
}

/* ====================================================================
   Reader: unlock_read
   ==================================================================== */

int IpcBuf::unlock_read()
{
    if (!is_reader()) {
        fprintf(stderr, "ipcbuf_unlock_read: state != READER\n");
        return -1;
    }

    if ((iread_ < 0) || (iread_ >= static_cast<int>(sync_->n_readers))) {
        fprintf(stderr, "ipcbuf_lock_read: iread not initialized\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_unlock_read[%d]: increment READER_CONN=%d\n",
            iread_,
            semctl(semid_data_[iread_], JUESMBUF_READER_CONN_SEM, GETVAL));
#endif

    if (ipc_semop(semid_data_[iread_], JUESMBUF_READER_CONN_SEM, 1, SEM_UNDO) < 0) {
        fprintf(stderr, "ipcbuf_disconnect: error increment READER_CONN\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_unlock_read[%d]: increment READ=%d\n",
            iread_,
            semctl(semid_connect_, JUESMBUF_READ_SEM, GETVAL));
#endif

    if (ipc_semop(semid_connect_, JUESMBUF_READ_SEM, 1, SEM_UNDO) < 0) {
        fprintf(stderr, "ipcbuf_unlock_read: error increment READ\n");
        return -1;
    }

    state_ = State::VIEWER;
    sync_->reader[iread_].r_state = static_cast<int>(State::DISCONNECTED);

    // check out
    // Records the start block number of the xfer
    // sync_->s_buf[xfer_] = sync_->reader[iread_].r_buf;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_unlock_read[%d]: r_state=%d\n",
            iread_,
            iread_,
            sync_->reader[iread_].r_state);
#endif
    iread_ = -1;

    return 0;
}

/* ====================================================================
   Reader: get_next_read (internal work function)
   ==================================================================== */

char* IpcBuf::get_next_read_work(IpcBuf* id, uint64_t* bytes, int flag)
{
    uint64_t start_byte = 0;
    uint64_t ibuf_val = UINT64_MAX;
    unsigned iread = static_cast<unsigned>(id->get_iread());

    id->interrupted_ = false;
    id->dropped_ = false;

    if (id->eod())
        return nullptr;

    if (id->is_reader()) {
        /* EOD is monotonic: once it is raised and this reader has consumed
           through the tail block, stop instead of parking on a ticket that
           will never be issued. mark_cleared's == test alone is not enough
           — a reader even one ticket past e_buf when EOD lands (seen with
           4+ concurrent readers on a loaded ring) would otherwise block
           forever on the last decrement. Strictly greater: e_buf is the
           index of the last deliverable ticket (the tail data block, or
           the zero-length EOD block itself when the writer closes after
           its last close_block) — a reader at e_buf must still be allowed
           to consume that ticket; mark_cleared then RSTOPs it.
           w_xfer > 0 excludes the create-time eod[]=1 initialisation: a
           real EOD always completes its xfer (w_xfer++ in mark_filled),
           while a fresh ring starts with eod[]=1 and e_buf[]=0 — without
           this a reader attaching before the writer's first SOD would see
           r_buf(0) >= e_buf(0) and stop before any data existed. */
        if (id->get_sync_ptr()->eod[id->get_xfer()] &&
            id->get_sync_ptr()->w_xfer > 0 &&
            id->get_sync_ptr()->reader[iread].r_buf >
                id->get_sync_ptr()->e_buf[id->get_xfer()]) {
            id->set_state(State::RSTOP);
            id->get_sync_ptr()->reader[iread].r_state =
                static_cast<int>(State::RSTOP);
            return nullptr;
        }
#ifdef _DEBUG
        fprintf(
            stderr,
            "ipcbuf_get_next_read: decrement[%d] full=%d\n",
            iread,
            __atomic_load_n(&id->get_sync_ptr()->reader[iread].full, __ATOMIC_SEQ_CST));
#endif
        // Block until full_count > 0, then atomically decrement
        if (atomic_blocking_decrement(&id->get_sync_ptr()->reader[iread].full,
                                      id->get_interrupt(),
                                      id->get_semid_connect()) < 0) {
            id->interrupted_ = true;
            fprintf(stderr, "ipcbuf_get_next_read: interrupted\n");
            return nullptr;
        }
#ifdef _DEBUG
        fprintf(
            stderr, "ipcbuf_get_next_read: decrement[%d] full worked!\n", iread);
#endif

        if (id->get_state() == State::READER) {
            id->set_xfer(id->get_sync_ptr()->reader[iread].r_xfer % JUESMBUF_XFERS);

#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_read: xfer=%ld start buf=%ld byte=%ld\n",
                    id->get_sync_ptr()->reader[iread].r_xfer,
                    id->get_sync_ptr()->s_buf[id->get_xfer()],
                    id->get_sync_ptr()->s_byte[id->get_xfer()]);
#endif

            id->set_state(State::READING);
            id->get_sync_ptr()->reader[iread].r_state = static_cast<int>(State::READING);

            /* The sod anchor may predate this reader's wake-up by more
               than a full ring: a reader that connects (or waits) while
               the stream is young and only gets its first ticket after
               the stream has wrapped would otherwise start on buffers
               overwritten several generations ago — every slot holds a
               complete block, but of the wrong generation, and the
               reader churns through thousands of mismatched blocks
               before catching up. Clamp the join point to the oldest
               buffer the ring still holds intact; only then does the
               sod byte offset apply. */
            uint64_t join_buf = id->get_sync_ptr()->s_buf[id->get_xfer()];
            uint64_t oldest_intact = 0;
            if (id->get_sync_ptr()->w_buf_curr > id->get_sync_ptr()->nbufs)
                oldest_intact = id->get_sync_ptr()->w_buf_curr - id->get_sync_ptr()->nbufs;
            if (join_buf < oldest_intact) {
                join_buf = oldest_intact;
                start_byte = 0;
            } else {
                start_byte = id->get_sync_ptr()->s_byte[id->get_xfer()];
            }
            id->get_sync_ptr()->reader[iread].r_buf = join_buf;

            /* Re-base this slot's backlog level at the join point. The
               full counter accumulates every fill since the ring was
               created (mark_filled increments it unconditionally), which
               only lines up with r_buf if the slot has consumed
               everything before the anchor. A slot claimed after several
               streams — or never used — carries surplus tickets for
               buffers before the join point and would start on stale
               data. The ticket for the join block itself was already
               consumed by the decrement above, so the correct level is
               (w_buf_curr - r_buf - 1): the pending fills AFTER it. An
               off-by-one here hands the reader one spurious ticket and
               it runs one block ahead of the writer, reading
               not-yet-filled slots (observed as streams of zeros in
               dada_speed). A mark_filled increment stomped by this
               store is benign: the reader just parks one fill longer;
               ticket/block alignment is unaffected. */
            __atomic_store_n(
                &id->get_sync_ptr()->reader[iread].full,
                static_cast<int>(id->get_sync_ptr()->w_buf_curr - join_buf - 1),
                __ATOMIC_SEQ_CST);

#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_read: increment SODACK=%d\n",
                    semctl(id->get_semid_data_at(iread), JUESMBUF_SODACK_SEM, GETVAL));
#endif

            /* Increment the start-of-data acknowledgement semaphore */
            if (ipc_semop(id->get_semid_data_at(iread), JUESMBUF_SODACK_SEM, 1, flag) <
                0) {
                fprintf(stderr, "ipcbuf_get_next_read: error increment SODACK\n");
                return nullptr;
            }
        }
        /* Drop-policy / reclaim awareness: if the writer lapped this
           reader, the ticket just consumed belongs to a block whose slot
           now holds different data. Re-anchor at the oldest intact block
           (same clamp as a mid-stream join), re-base the backlog level
           the same way, and flag it so the caller can account for the
           skipped blocks. With the default DropPolicy::NEVER the writer
           blocks instead, so this cannot fire. */
        uint64_t oldest_intact = 0;
        if (id->get_sync_ptr()->w_buf_curr > id->get_sync_ptr()->nbufs)
            oldest_intact = id->get_sync_ptr()->w_buf_curr - id->get_sync_ptr()->nbufs;
        if (id->get_sync_ptr()->reader[iread].r_buf < oldest_intact) {
            id->get_sync_ptr()->reader[iread].r_buf = oldest_intact;
            __atomic_store_n(
                &id->get_sync_ptr()->reader[iread].full,
                static_cast<int>(id->get_sync_ptr()->w_buf_curr - oldest_intact - 1),
                __ATOMIC_SEQ_CST);
            id->dropped_ = true;
        }

        ibuf_val = id->get_sync_ptr()->reader[iread].r_buf;

    } else {
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get_next_read: not reader\n");
#endif
        iread = 0;
        if (id->get_state() == State::VIEWER) {
#ifdef _DEBUG
            fprintf(
                stderr,
                "ipcbuf_get_next_read: start viewing xfer=%ld start buf=%ld byte=%ld\n",
                id->get_sync_ptr()->reader[iread].r_xfer,
                id->get_sync_ptr()->s_buf[id->get_xfer()],
                id->get_sync_ptr()->s_byte[id->get_xfer()]);
#endif
            id->set_xfer(id->get_sync_ptr()->reader[iread].r_xfer % JUESMBUF_XFERS);
            id->set_state(State::VIEWING);

            id->set_viewbuf(id->get_sync_ptr()->s_buf[id->get_xfer()]);
            start_byte = id->get_sync_ptr()->s_byte[id->get_xfer()];

            /* Viewer seek to the end of data */
            if (id->get_sync_ptr()->w_buf_curr > id->get_viewbuf() + 1) {
#ifdef _DEBUG
                fprintf(stderr, "ipcbuf_get_next_read: viewer seek to end of data\n");
#endif
                id->set_viewbuf(id->get_sync_ptr()->w_buf_curr - 1);
                start_byte = 0;
            }
        }

#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_get_next_read: sync->w_buf_curr=%ld viewbuf=%ld\n",
                id->get_sync_ptr()->w_buf_curr,
                id->get_viewbuf());
#endif

        /* Viewers wait until w_buf_curr is incremented without semaphore ops */
        while (id->get_sync_ptr()->w_buf_curr <= id->get_viewbuf()) {
#ifdef _DEBUG
            fprintf(
                stderr,
                "ipcbuf_get_next_read: sync->eod[%ld]=%d r_buf[%d]=%ld e_buf[%ld]=%ld\n",
                id->get_xfer(),
                id->get_sync_ptr()->eod[id->get_xfer()],
                iread,
                id->get_sync_ptr()->reader[iread].r_buf,
                id->get_xfer(),
                id->get_sync_ptr()->e_buf[id->get_xfer()]);
#endif
            if (id->get_sync_ptr()->eod[id->get_xfer()] &&
                id->get_sync_ptr()->reader[iread].r_buf &&
                id->get_sync_ptr()->reader[iread].r_buf >=
                    id->get_sync_ptr()->e_buf[id->get_xfer()]) {
                id->set_state(State::VSTOP);
                break;
            }

            if (interrupt_raised(id->interrupt_)) {
                id->interrupted_ = true;
                fprintf(stderr, "ipcbuf_get_next_read: interrupted\n");
                return nullptr;
            }

            /* Sleep on the writer-notification counter in bounded futex
               slices: woken as soon as mark_filled advances w_buf_curr,
               and re-checked against the interrupt flag every slice. */
            int seen =
                __atomic_load_n(&id->get_sync_ptr()->w_notify, __ATOMIC_SEQ_CST);
#ifdef __linux__
            futex_wait(&id->get_sync_ptr()->w_notify, seen, 200);
#else
            float_sleep(0.1);
#endif
        }

        if (id->get_viewbuf() + id->get_sync_ptr()->nbufs <
            id->get_sync_ptr()->w_buf_curr) {
            id->set_viewbuf(id->get_sync_ptr()->w_buf_curr - id->get_sync_ptr()->nbufs +
                            1);
        }

        ibuf_val = id->get_viewbuf();
        id->set_viewbuf(id->get_viewbuf() + 1);

#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get_next_read: ibuf=%ld\n", ibuf_val);
#endif
    }
    ibuf_val %= id->get_sync_ptr()->nbufs;
    id->last_read_buf_ = ibuf_val;

    if (bytes) {
        if (id->get_sync_ptr()->eod[id->get_xfer()] &&
            id->get_sync_ptr()->reader[iread].r_buf >=
                id->get_sync_ptr()->e_buf[id->get_xfer()]) {
            *bytes = id->get_sync_ptr()->e_byte[id->get_xfer()] - start_byte;
        } else {
            *bytes = id->get_sync_ptr()->bufsz - start_byte;
        }
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_read: returning ptr=%p + %lu\n",
            static_cast<void*>(id->get_buffer_ptr(ibuf_val)),
            start_byte);
#endif

    return id->get_buffer_ptr(ibuf_val) + start_byte;
}

char* IpcBuf::get_next_read(uint64_t* bytes)
{
    return get_next_read_work(this, bytes, 0);
}

/* ====================================================================
   Viewer: get_next_readable
   ==================================================================== */

char* IpcBuf::get_next_readable(uint64_t* bytes, char* interrupt)
{
    uint64_t ibuf_val = 0;
    uint64_t start_byte = 0;

    interrupted_ = false;

    if (eod())
        return nullptr;

    // Only supports viewers
    if (state_ != State::VIEWER && state_ != State::VIEWING) {
        fprintf(stderr, "ipcbuf_get_next_readable: was not a viewer\n");
        return nullptr;
    }

    int iread = 0;

    xfer_ = sync_->reader[iread].r_xfer % JUESMBUF_XFERS;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_readable: xfer=%ld start buf=%ld byte=%ld\n",
            sync_->reader[iread].r_xfer,
            sync_->s_buf[xfer_],
            sync_->s_byte[xfer_]);
#endif

    viewbuf_ = sync_->s_buf[xfer_];
    start_byte = sync_->s_byte[xfer_];

    // The viewbuf is the current r_buf, lowest of all readers
    viewbuf_ = sync_->reader[iread].r_buf;
    for (unsigned i = 1; i < sync_->n_readers; ++i) {
        if (sync_->reader[i].r_buf < viewbuf_) {
            viewbuf_ = sync_->reader[i].r_buf;
        }
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_readable: viewbuf=%lu sync->w_buf_curr=%lu\n",
            viewbuf_,
            sync_->w_buf_curr);
#endif

    // Viewers wait until w_buf_curr is incremented
    while (sync_->w_buf_curr <= viewbuf_) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_get_next_readable: w_buf_curr=%lu eod[%ld]=%d "
                "r_buf[%d]=%ld e_buf[%ld]=%ld\n",
                sync_->w_buf_curr,
                xfer_,
                sync_->eod[xfer_],
                iread,
                sync_->reader[iread].r_buf,
                xfer_,
                sync_->e_buf[xfer_]);
#endif
        if (interrupt && *interrupt) {
            return nullptr;
        }

        if (interrupt_raised(interrupt_)) {
            interrupted_ = true;
            fprintf(stderr, "ipcbuf_get_next_readable: interrupted\n");
            return nullptr;
        }

        if (ring_gone(semid_connect_)) {
            fprintf(stderr, "ipcbuf_get_next_readable: ring was destroyed\n");
            return nullptr;
        }

        /* Sleep on the writer-notification counter in bounded futex
           slices instead of polling at 100 ms. */
        int seen = __atomic_load_n(&sync_->w_notify, __ATOMIC_SEQ_CST);
#ifdef __linux__
        futex_wait(&sync_->w_notify, seen, 200);
#else
        float_sleep(0.1);
#endif
    }

    state_ = State::VIEWING;
    ibuf_val = viewbuf_ % sync_->nbufs;
    last_read_buf_ = ibuf_val;

    // Compute the number of bytes available
    if (bytes) {
        if (sync_->eod[xfer_] && sync_->reader[iread].r_buf >= sync_->e_buf[xfer_]) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_readable: xfer=%d EOD=true "
                    "r_buf=%ld == e_buf=%ld\n",
                    static_cast<int>(xfer_),
                    sync_->reader[iread].r_buf,
                    sync_->e_buf[xfer_]);
#endif
            *bytes = sync_->e_byte[xfer_] - start_byte;
        } else {
            *bytes = sync_->bufsz - start_byte;
        }
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_readable: returning ptr=%p + %lu bytes=%lu\n",
            static_cast<void*>(buffer_[ibuf_val]),
            start_byte,
            bytes ? *bytes : 0UL);
#endif

    return buffer_[ibuf_val] + start_byte;
}

/* ====================================================================
   Reader: mark_cleared
   ==================================================================== */

int IpcBuf::mark_cleared()
{
    if (state_ != State::READING) {
        fprintf(stderr, "ipcbuf_mark_cleared: not reading\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_mark_cleared: increment reader[%d].clear=%d\n",
            iread_,
            __atomic_load_n(&sync_->reader[iread_].clear, __ATOMIC_SEQ_CST));
#endif

    /* Wake the writer in case it is parked waiting for this ticket. */
    atomic_wake_add(&sync_->reader[iread_].clear, 1);

    /* >= (not ==): EOD is monotonic — a reader that reaches e_buf, or
       somehow finds itself past it, must stop rather than keep counting. */
    if (sync_->eod[xfer_] && sync_->reader[iread_].r_buf >= sync_->e_buf[xfer_]) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_mark_cleared: increment EODACK=%d; reader[%d].clear=%d\n",
                semctl(semid_data_[iread_], JUESMBUF_EODACK_SEM, GETVAL),
                iread_,
                __atomic_load_n(&sync_->reader[iread_].clear, __ATOMIC_SEQ_CST));
#endif

        state_ = State::RSTOP;
        sync_->reader[iread_].r_state = static_cast<int>(State::RSTOP);

        sync_->reader[iread_].r_xfer++;
        xfer_ = sync_->reader[iread_].r_xfer % JUESMBUF_XFERS;

        if (ipc_semop(semid_data_[iread_], JUESMBUF_EODACK_SEM, 1, 0) < 0) {
            fprintf(stderr, "ipcbuf_mark_cleared: error incrementing EODACK\n");
            return -1;
        }
    } else {
#ifdef _DEBUG
        fprintf(
            stderr, "ipcbuf_mark_cleared: increment r_buf=%ld\n", sync_->reader[iread_].r_buf);
#endif
        sync_->reader[iread_].r_buf++;
    }

    return 0;
}

/* ====================================================================
   Per-buffer metadata (layout v3)
   ==================================================================== */

int IpcBuf::set_block_meta(uint64_t seq, uint64_t user0, uint64_t user1, uint32_t flags)
{
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_set_block_meta: process is not writer\n");
        return -1;
    }
    if (!meta_) {
        fprintf(stderr, "ipcbuf_set_block_meta: no metadata area\n");
        return -1;
    }

    /* The block being filled is w_buf_curr (w_buf_next is one ahead);
       mark_filled publishes this same index, so a slot written here
       becomes visible to readers exactly when the data does. */
    ipcbufmeta_t* m = &meta_[sync_->w_buf_curr % sync_->nbufs];
    m->seq = seq;
    m->user[0] = user0;
    m->user[1] = user1;
    m->flags = flags;
    return 0;
}

const ipcbufmeta_t* IpcBuf::get_block_meta() const
{
    if (!meta_ || !sync_)
        return nullptr;
    return &meta_[last_read_buf_ % sync_->nbufs];
}

void IpcBuf::set_drop_policy(DropPolicy policy, uint64_t max_lag_blocks)
{
    drop_policy_ = policy;
    drop_max_lag_ = max_lag_blocks;
}

uint64_t IpcBuf::lag_blocks(int iread) const
{
    if (!sync_)
        return 0;
    if (iread < 0)
        iread = iread_;
    if (iread < 0 || iread >= static_cast<int>(sync_->n_readers))
        return 0;
    uint64_t r_buf = sync_->reader[iread].r_buf;
    return (sync_->w_buf_next > r_buf) ? (sync_->w_buf_next - r_buf) : 0;
}

int64_t IpcBuf::tell_read() const
{
    if (eod())
        return -1;

    if (state_ == State::READING)
        return static_cast<int64_t>(tell(sync_->reader[iread_].r_buf));
    else if (state_ == State::VIEWING)
        return static_cast<int64_t>(tell(viewbuf_));
    else
        return 0;
}

} // namespace jue
