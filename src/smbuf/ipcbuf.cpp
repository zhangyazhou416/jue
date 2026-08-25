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
#include <fstream>

#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>

#include <sched.h>
#include <sys/select.h>
#include <ctime>

#include "smbuf/ipcutil.h"

#ifdef HAVE_CUDA
#include "smbuf/ipcutil_cuda.h"
#endif

#define _DEBUG 1

namespace {

/* Start with some random key increment for all of the pieces */
int key_increment = 0x00010000;

void float_sleep(float seconds)
{
    struct timeval t;
    t.tv_sec = static_cast<int>(seconds);
    seconds -= t.tv_sec;
    t.tv_usec = static_cast<int>(seconds * 1e6);
    select(0, nullptr, nullptr, nullptr, &t);
}

/* ---- Atomic spin-wait helpers (replaces System V semop blocking) ---- */

static int get_optimal_spin_limit()
{
    static int limit = 1000; // 默认值
    static bool initialized = false;

    if (!initialized) {
        std::ifstream freq("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq");
        if (freq.is_open()) {
            int max_freq_khz;
            freq >> max_freq_khz;
            // 高频 CPU 可以适当增加自旋次数（比如 3GHz 以上翻倍）
            if (max_freq_khz > 3000000) {
                limit = 2000;
            }
            freq.close();
        }
        initialized = true;
    }
    return limit;
}

/* CPU relax for short spin loops */
static inline void spin_pause(int& spins)
{
    static int spin_limit = get_optimal_spin_limit();

    if (spins < spin_limit) {
#if defined(__x86_64__)
        __asm__ volatile("pause");
#elif defined(__aarch64__)
        __asm__ volatile("yield");
#endif
        spins++;
    } else {
        sched_yield();
    }
}

/* Decrement an atomic counter, blocking until counter > 0.
   Replaces semop(sem, -1, 0) — the kernel-blocking decrement.
   Uses GCC __atomic_* builtins (header-free, C/C++ compatible). */
static inline int atomic_blocking_decrement(int* counter)
{
    int spins = 0;
    int old_val, new_val;

    do {
        old_val = __atomic_load_n(counter, __ATOMIC_SEQ_CST);
        if (old_val <= 0) {
            spin_pause(spins);
            continue;
        }
        spins = 0;
        new_val = old_val - 1;
    } while (!__atomic_compare_exchange_n(
        counter, &old_val, new_val, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));

    return new_val;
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
    sync_ = other.sync_;
    syncid_ = other.syncid_;
    semid_connect_ = other.semid_connect_;

    semid_data_ = std::move(other.semid_data_);
    shmid_ = std::move(other.shmid_);
    buffer_ = std::move(other.buffer_);
    shm_addr_ = std::move(other.shm_addr_);
    count_ = other.count_;
    shmkey_ = other.shmkey_;
#ifdef HAVE_CUDA
    cuda_handles_ = other.cuda_handles_;
#endif

    // Reset source to safe disconnected state
    other.state_ = State::DISCONNECTED;
    other.iread_ = -1;
    other.sync_ = nullptr;
    other.syncid_ = -1;
    other.semid_connect_ = -1;
    other.count_ = nullptr;
    other.shmkey_ = nullptr;
#ifdef HAVE_CUDA
    other.cuda_handles_ = nullptr;
#endif
}

/* ====================================================================
   Internal: sync_get — allocate shared memory for the sync struct
   ==================================================================== */

int IpcBuf::sync_get(key_t key, uint64_t nbufs, int flag)
{
    size_t required = sizeof(ipcsync_t) + sizeof(char) * nbufs + sizeof(key_t) * nbufs;
#ifdef HAVE_CUDA
    // GPU IPC handles live in the same shm segment, right after shmkey_
    required += sizeof(cudaIpcMemHandle_t) * nbufs;
#endif

    sync_ = static_cast<ipcsync_t*>(ipc_alloc(key, required, flag, &syncid_));
    if (sync_ == nullptr) {
        fprintf(stderr, "ipcsync_get: ipc_alloc error\n");
        return -1;
    }

    if (nbufs == 0)
        nbufs = sync_->nbufs;

    // count_ points right after the ipcsync_t in shared memory
    count_ = reinterpret_cast<char*>(sync_ + 1);

    // shmkey_ points right after count_ in shared memory
    shmkey_ = reinterpret_cast<key_t*>(count_ + nbufs);

#ifdef HAVE_CUDA
    // cuda_handles_ points right after shmkey_ in shared memory
    cuda_handles_ = reinterpret_cast<cudaIpcMemHandle_t*>(shmkey_ + nbufs);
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

    // Shared memory data semaphores
    semid_data_.resize(sync_->n_readers);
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

    buffer_.resize(sync_->nbufs);
    shm_addr_.resize(sync_->nbufs);
    shmid_.resize(sync_->nbufs);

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
    key += key_increment;
    sync_->semkey_connect = key;

    // Set semkey for each reader
    for (uint64_t iread = 0; iread < JUESMBUF_READERS; ++iread) {
        key += key_increment;
        sync_->semkey_data[iread] = key;
    }

    for (uint64_t ibuf = 0; ibuf < nbufs; ++ibuf) {
        count_[ibuf] = 0;
        key += key_increment;
        shmkey_[ibuf] = key;
    }

    sync_->w_buf_curr = 0;
    sync_->w_buf_next = 0;
    sync_->w_xfer = 0;
    sync_->w_state = static_cast<int>(State::DISCONNECTED);

    for (uint64_t iread = 0; iread < JUESMBUF_READERS; ++iread) {
        sync_->r_bufs[iread] = 0;
        sync_->r_xfers[iread] = 0;
        sync_->r_states[iread] = static_cast<int>(State::DISCONNECTED);
        sync_->clear_count[iread] = 0;
    }

    buffer_ = {};
    viewbuf_ = 0;
    xfer_ = 0;
    soclock_buf_ = 0;
    iread_ = -1;

    retval = buf_get(flag, static_cast<int>(num_readers));
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: ipcbuf_get error\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_create: syncid=%d semid=%d\n", syncid_, semid_connect_);
#endif

    // Ready to be locked by writer and reader processes
    retval = ipc_semop(semid_connect_, JUESMBUF_WRITE_SEM, 1, 0);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: error incrementing WRITE\n");
        return -1;
    }

    retval = ipc_semop(
        semid_connect_, JUESMBUF_READ_SEM, static_cast<short>(sync_->n_readers), 0);
    if (retval < 0) {
        fprintf(stderr, "ipcbuf_create: error incrementing READ\n");
        return -1;
    }

    // Ready for writer to decrement when it needs to set SOD/EOD
    for (uint64_t iread = 0; iread < num_readers; ++iread) {
        retval = ipc_semop(semid_data_[iread], JUESMBUF_SODACK_SEM, JUESMBUF_XFERS, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing SODACK for reader %ld\n",
                    iread);
            return -1;
        }

        retval = ipc_semop(semid_data_[iread], JUESMBUF_EODACK_SEM, JUESMBUF_XFERS, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing EODACK for reader %ld\n",
                    iread);
            return -1;
        }

        retval = ipc_semop(semid_data_[iread], JUESMBUF_READER_CONN_SEM, 1, 0);
        if (retval < 0) {
            fprintf(stderr,
                    "ipcbuf_create: error incrementing READER_CONN for reader %ld\n",
                    iread);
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

    state_ = State::DISCONNECTED;
    iread_ = -1;

    return 0;
}

/* ====================================================================
   Lifetime: destroy
   ==================================================================== */

int IpcBuf::destroy()
{
    if (state_ == State::DISCONNECTED) {
        fprintf(stderr, "ipcbuf_destroy: not connected\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_destroy: semid_connect=%d\n", semid_connect_);
#endif

    for (uint64_t iread = 0; iread < sync_->n_readers; iread++) {
        if (semid_data_[iread] > -1 && semctl(semid_data_[iread], 0, IPC_RMID) < 0)
            perror("ipcbuf_destroy: semctl");
        semid_data_[iread] = -1;
    }

    // The connect semaphore is acquired by buf_get in both the create and
    // connect paths. Removing the per-reader sets above but not this one leaks
    // it across destroys, so recreating the same key then fails with EEXIST.
    if (semid_connect_ > -1 && semctl(semid_connect_, 0, IPC_RMID) < 0)
        perror("ipcbuf_destroy: connect semctl");
    semid_connect_ = -1;

    for (uint64_t ibuf = 0; ibuf < sync_->nbufs; ++ibuf) {
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_destroy: id[%ld]=%x\n", ibuf, shmid_[ibuf]);
#endif

#ifdef HAVE_CUDA
        if (sync_->on_device_id >= 0) {
            // Free the CUDA memory allocation on device
            ipc_dealloc_cuda(buffer_[ibuf], sync_->on_device_id);
            // No shmdt or shmctl needed — the cudaIpcMemHandle_t is embedded
            // in the sync shm (cleaned up below).
        } else
#endif
        {
            // Detach from the shared memory segment
            if (buffer_[ibuf] && shmdt(buffer_[ibuf]) < 0)
                perror("ipcbuf_destroy: shmdt(buffer)");
        }

        if (buffer_[ibuf])
            buffer_[ibuf] = nullptr;

        // Only destroy shm segments for CPU buffers; CUDA buffers have shmid_ = -1
        if (shmid_[ibuf] > -1 && shmctl(shmid_[ibuf], IPC_RMID, nullptr) < 0)
            perror("ipcbuf_destroy: buf shmctl");
    }

    buffer_.clear();
    shmid_.clear();
    semid_data_.clear();

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_destroy: syncid=%d\n", syncid_);
#endif

    if (sync_ && shmdt(sync_) < 0)
        perror("ipcbuf_destroy: shmdt(sync)");
    if (syncid_ > -1 && shmctl(syncid_, IPC_RMID, nullptr) < 0)
        perror("ipcbuf_destroy: sync shmctl");

    sync_ = nullptr;
    syncid_ = -1;

    state_ = State::DISCONNECTED;
    iread_ = -1;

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

    /* Changed to fix a bug where a reader is still reading this xfer
       and the writer wants to start writing to it... */
    if (sync_->w_buf_curr == 0)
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
                "ipcbuf_enable_sod: increment full_count[%ld]=%d by %ld\n",
                iread,
                __atomic_load_n(&sync_->full_count[iread], __ATOMIC_SEQ_CST),
                new_bufs);
#endif
        if (new_bufs)
            __atomic_fetch_add(
                &sync_->full_count[iread], static_cast<int>(new_bufs), __ATOMIC_SEQ_CST);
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

    while (count_[ibuf]) {
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get_next_write: count[%ld]=%u\n", ibuf, count_[ibuf]);
#endif
        /* Decrement each reader's clear_count — blocks if any reader
           hasn't yet cleared this buffer slot. */
        for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_write: decrement clear_count[%ld]=%d\n",
                    iread,
                    __atomic_load_n(&sync_->clear_count[iread], __ATOMIC_SEQ_CST));
#endif
            atomic_blocking_decrement(&sync_->clear_count[iread]);
        }

        count_[ibuf]--;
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
    /* Must be the designated writer */
    if (!is_writer()) {
        fprintf(stderr, "ipcbuf_zero_next_write: process is not writer\n");
        return -1;
    }

    // Get the next buffer to be written
    uint64_t next_buf = (sync_->w_buf_next) % sync_->nbufs;

    bool have_cleared = false;
    while (!have_cleared) {
        have_cleared = true;
        // Check that each reader has at least 1 clear buffer
        for (unsigned iread = 0; iread < sync_->n_readers; ++iread) {
            if (__atomic_load_n(&sync_->clear_count[iread], __ATOMIC_SEQ_CST) == 0) {
                have_cleared = false;
                break;
            }
        }
        if (!have_cleared) {
            float_sleep(0.01);
        }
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
                "ipcbuf_mark_filled: increment full_count[%d]=%d\n",
                iread,
                __atomic_load_n(&sync_->full_count[iread], __ATOMIC_SEQ_CST));
#endif
        __atomic_fetch_add(&sync_->full_count[iread], 1, __ATOMIC_SEQ_CST);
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

uint64_t IpcBuf::get_read_count() const { return sync_->r_bufs[0]; }

uint64_t IpcBuf::get_read_count_iread(unsigned iread) const { return sync_->r_bufs[iread]; }

uint64_t IpcBuf::get_read_index() const { return sync_->r_bufs[0] % sync_->nbufs; }

uint64_t IpcBuf::get_nclear() const
{
    if (iread_ >= 0)
        return get_nclear_iread(iread_);
    return get_nclear_iread(0);
}

uint64_t IpcBuf::get_nclear_iread(int iread) const
{
    return static_cast<uint64_t>(
        __atomic_load_n(&sync_->clear_count[iread], __ATOMIC_SEQ_CST));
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
        __atomic_load_n(&sync_->full_count[iread], __ATOMIC_SEQ_CST));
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
    return (val >= 0) ? static_cast<uint64_t>(val) : static_cast<uint64_t>(val);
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
    return (val >= 0) ? static_cast<uint64_t>(val) : static_cast<uint64_t>(val);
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
    sync_->w_buf_next = sync_->w_buf_curr;
    sync_->e_buf[xfer_] = sync_->w_buf_curr;
    sync_->e_byte[xfer_] = sync_->bufsz;
    sync_->eod[xfer_] = 1;

    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
        sync_->r_xfers[iread] = sync_->w_xfer;
        sync_->r_bufs[iread] = sync_->w_buf_curr;
    }

    return 0;
}

int IpcBuf::hard_reset()
{
    sync_->w_buf_curr = 0;
    sync_->w_buf_next = 0;
    sync_->w_xfer = 0;

    for (uint64_t iread = 0; iread < sync_->n_readers; ++iread) {
        sync_->r_bufs[iread] = 0;
        sync_->r_xfers[iread] = 0;
    }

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
            if (sync_->r_bufs[iread] < xfers_val[ipos]) {
                bool used = false;
                for (unsigned ipos2 = 0; ipos2 < ipos; ipos2++) {
                    if (xfers_pos[ipos2] == iread)
                        used = true;
                }
                if (!used) {
                    xfers_val[ipos] = sync_->r_bufs[iread];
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
        stderr, "ipcbuf_lock_read: r_states[%d]=%d\n", iread_, sync_->r_states[iread_]);
#endif

    if (sync_->r_states[iread_] == static_cast<int>(State::DISCONNECTED))
        state_ = State::READER;
    else
        state_ = State::READING;
    sync_->r_states[iread_] = static_cast<int>(state_);

    xfer_ = sync_->r_xfers[iread_] % JUESMBUF_XFERS;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_lock_read: xfer=%ld start buf=%ld byte=%ld\n",
            sync_->r_xfers[iread_],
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
    sync_->r_states[iread_] = static_cast<int>(State::DISCONNECTED);

    // check out
    // Records the start block number of the xfer
    // sync_->s_buf[xfer_] = sync_->r_bufs[iread_];

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_unlock_read[%d]: r_states[%d]=%d\n",
            iread_,
            iread_,
            sync_->r_states[iread_]);
#endif
    iread_ = -1;

    return 0;
}

/* ====================================================================
   Reader: get_next_read (internal work function)
   ==================================================================== */

static char* get_next_read_work(IpcBuf* id, uint64_t* bytes, int flag)
{
    uint64_t start_byte = 0;
    uint64_t ibuf_val = UINT64_MAX;
    unsigned iread = static_cast<unsigned>(id->get_iread());

    if (id->eod())
        return nullptr;

    if (id->is_reader()) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_get_next_read: decrement[%d] full_count=%d\n",
                iread,
                __atomic_load_n(&id->get_sync_ptr()->full_count[iread], __ATOMIC_SEQ_CST));
#endif
        // Block until full_count > 0, then atomically decrement
        atomic_blocking_decrement(&id->get_sync_ptr()->full_count[iread]);
#ifdef _DEBUG
        fprintf(
            stderr, "ipcbuf_get_next_read: decrement[%d] full_count worked!\n", iread);
#endif

        if (id->get_state() == State::READER) {
            id->set_xfer(id->get_sync_ptr()->r_xfers[iread] % JUESMBUF_XFERS);

#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_read: xfer=%ld start buf=%ld byte=%ld\n",
                    id->get_sync_ptr()->r_xfers[iread],
                    id->get_sync_ptr()->s_buf[id->get_xfer()],
                    id->get_sync_ptr()->s_byte[id->get_xfer()]);
#endif

            id->set_state(State::READING);
            id->get_sync_ptr()->r_states[iread] = static_cast<int>(State::READING);

            id->get_sync_ptr()->r_bufs[iread] = id->get_sync_ptr()->s_buf[id->get_xfer()];
            start_byte = id->get_sync_ptr()->s_byte[id->get_xfer()];

#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_read: increment SODACK=%d\n",
                    semctl(id->get_semid_data_at(iread), JUESMBUF_SODACK_SEM, GETVAL));
#endif

            /* Increment the start-of-data acknowledgement semaphore */
            if (ipc_semop(id->get_semid_data_at(iread), JUESMBUF_SODACK_SEM, 1, flag) < 0) {
                fprintf(stderr, "ipcbuf_get_next_read: error increment SODACK\n");
                return nullptr;
            }
        }
        ibuf_val = id->get_sync_ptr()->r_bufs[iread];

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
                id->get_sync_ptr()->r_xfers[iread],
                id->get_sync_ptr()->s_buf[id->get_xfer()],
                id->get_sync_ptr()->s_byte[id->get_xfer()]);
#endif
            id->set_xfer(id->get_sync_ptr()->r_xfers[iread] % JUESMBUF_XFERS);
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
                "ipcbuf_get_next_read: sync->eod[%ld]=%d r_bufs[%d]=%ld e_buf[%ld]=%ld\n",
                id->get_xfer(),
                id->get_sync_ptr()->eod[id->get_xfer()],
                iread,
                id->get_sync_ptr()->r_bufs[iread],
                id->get_xfer(),
                id->get_sync_ptr()->e_buf[id->get_xfer()]);
#endif
            if (id->get_sync_ptr()->eod[id->get_xfer()] && id->get_sync_ptr()->r_bufs[iread] &&
                id->get_sync_ptr()->r_bufs[iread] == id->get_sync_ptr()->e_buf[id->get_xfer()]) {
                id->set_state(State::VSTOP);
                break;
            }

            float_sleep(0.1);
        }

        if (id->get_viewbuf() + id->get_sync_ptr()->nbufs < id->get_sync_ptr()->w_buf_curr) {
            id->set_viewbuf(id->get_sync_ptr()->w_buf_curr - id->get_sync_ptr()->nbufs + 1);
        }

        ibuf_val = id->get_viewbuf();
        id->set_viewbuf(id->get_viewbuf() + 1);

#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get_next_read: ibuf=%ld\n", ibuf_val);
#endif
    }
    ibuf_val %= id->get_sync_ptr()->nbufs;

    if (bytes) {
        if (id->get_sync_ptr()->eod[id->get_xfer()] &&
            id->get_sync_ptr()->r_bufs[iread] == id->get_sync_ptr()->e_buf[id->get_xfer()]) {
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

    if (eod())
        return nullptr;

    // Only supports viewers
    if (state_ != State::VIEWER && state_ != State::VIEWING) {
        fprintf(stderr, "ipcbuf_get_next_readable: was not a viewer\n");
        return nullptr;
    }

    int iread = 0;

    xfer_ = sync_->r_xfers[iread] % JUESMBUF_XFERS;

#ifdef _DEBUG
    fprintf(stderr,
            "ipcbuf_get_next_readable: xfer=%ld start buf=%ld byte=%ld\n",
            sync_->r_xfers[iread],
            sync_->s_buf[xfer_],
            sync_->s_byte[xfer_]);
#endif

    viewbuf_ = sync_->s_buf[xfer_];
    start_byte = sync_->s_byte[xfer_];

    // The viewbuf is the current r_buf, lowest of all readers
    viewbuf_ = sync_->r_bufs[iread];
    for (unsigned i = 1; i < sync_->n_readers; ++i) {
        if (sync_->r_bufs[i] < viewbuf_) {
            viewbuf_ = sync_->r_bufs[i];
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
                "r_bufs[%d]=%ld e_buf[%ld]=%ld\n",
                sync_->w_buf_curr,
                xfer_,
                sync_->eod[xfer_],
                iread,
                sync_->r_bufs[iread],
                xfer_,
                sync_->e_buf[xfer_]);
#endif
        if (interrupt && *interrupt) {
            return nullptr;
        }

        float_sleep(0.1);
    }

    state_ = State::VIEWING;
    ibuf_val = viewbuf_ % sync_->nbufs;

    // Compute the number of bytes available
    if (bytes) {
        if (sync_->eod[xfer_] && sync_->r_bufs[iread] == sync_->e_buf[xfer_]) {
#ifdef _DEBUG
            fprintf(stderr,
                    "ipcbuf_get_next_readable: xfer=%d EOD=true "
                    "r_buf=%ld == e_buf=%ld\n",
                    static_cast<int>(xfer_),
                    sync_->r_bufs[iread],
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
            "ipcbuf_mark_cleared: increment clear_count[%d]=%d\n",
            iread_,
            __atomic_load_n(&sync_->clear_count[iread_], __ATOMIC_SEQ_CST));
#endif

    __atomic_fetch_add(&sync_->clear_count[iread_], 1, __ATOMIC_SEQ_CST);

    if (sync_->eod[xfer_] && sync_->r_bufs[iread_] == sync_->e_buf[xfer_]) {
#ifdef _DEBUG
        fprintf(stderr,
                "ipcbuf_mark_cleared: increment EODACK=%d; clear_count[%d]=%d\n",
                semctl(semid_data_[iread_], JUESMBUF_EODACK_SEM, GETVAL),
                iread_,
                __atomic_load_n(&sync_->clear_count[iread_], __ATOMIC_SEQ_CST));
#endif

        state_ = State::RSTOP;
        sync_->r_states[iread_] = static_cast<int>(State::RSTOP);

        sync_->r_xfers[iread_]++;
        xfer_ = sync_->r_xfers[iread_] % JUESMBUF_XFERS;

        if (ipc_semop(semid_data_[iread_], JUESMBUF_EODACK_SEM, 1, 0) < 0) {
            fprintf(stderr, "ipcbuf_mark_cleared: error incrementing EODACK\n");
            return -1;
        }
    } else {
#ifdef _DEBUG
        fprintf(
            stderr, "ipcbuf_mark_cleared: increment r_buf=%ld\n", sync_->r_bufs[iread_]);
#endif
        sync_->r_bufs[iread_]++;
    }

    return 0;
}

/* ====================================================================
   Reader: tell_read
   ==================================================================== */

int64_t IpcBuf::tell_read() const
{
    if (eod())
        return -1;

    if (state_ == State::READING)
        return static_cast<int64_t>(tell(sync_->r_bufs[iread_]));
    else if (state_ == State::VIEWING)
        return static_cast<int64_t>(tell(viewbuf_));
    else
        return 0;
}

} // namespace jue
