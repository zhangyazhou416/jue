#ifndef __JUESMBUF_IPCSYNC_H
#define __JUESMBUF_IPCSYNC_H

/* ************************************************************************

   ipcsync_t - shared memory layout for the ring buffer control structure.
   This struct resides in System V shared memory and MUST remain a
   C-compatible POD type for cross-process binary compatibility.

   ************************************************************************ */

#include <sys/types.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JUESMBUF_XFERS   8   /* total transfers in buffer */
#define JUESMBUF_READERS 8   /* maximum number of readers */

#define JUESMBUF_CONN_NSEM 2   /* total number of connection semaphores */
#define JUESMBUF_DATA_NSEM 5   /* total number of data semaphores */

/* Semaphore indices for connection semaphore array */
#define JUESMBUF_WRITE_SEM 0   /* semaphore locks writer status */
#define JUESMBUF_READ_SEM  1   /* semaphore locks reader (+clear) status */

/* Semaphore indices for data semaphore array.
   FULL (2) and CLEAR (3) replaced by atomic counters in ipcsync_t;
   indices kept for semaphore set sizing compatibility. */
#define JUESMBUF_SODACK_SEM      0   /* acknowledgement of start of data */
#define JUESMBUF_EODACK_SEM      1   /* acknowledgement of end of data */
#define JUESMBUF_FULL_SEM        2   /* [deprecated] now atomic full_count[] */
#define JUESMBUF_CLEAR_SEM       3   /* [deprecated] now atomic clear_count[] */
#define JUESMBUF_READER_CONN_SEM 4   /* reader connected semaphore */

typedef struct {
    key_t semkey_connect;                        /* semaphore key for connecting to shared memory */
    key_t semkey_data[JUESMBUF_READERS];         /* semaphore keys for reading/writing shared memory */

    uint64_t nbufs;                              /* the number of buffers in the ring */
    uint64_t bufsz;                              /* the size of the buffers in the ring */

    uint64_t w_buf_next;                         /* count of next buffer to write */
    uint64_t w_buf_curr;                         /* count of current buffer to write */
    int      w_state;                            /* the state of the writer */
    uint64_t w_xfer;                             /* the current write transfer number */

    uint64_t r_bufs[JUESMBUF_READERS];           /* count of next buffer to read */
    int      r_states[JUESMBUF_READERS];         /* the state of the reader */
    uint64_t r_xfers[JUESMBUF_READERS];          /* the current read transfer number */
    unsigned n_readers;                          /* number of readers */

    /* the first valid buffer when sod is raised */
    uint64_t s_buf[JUESMBUF_XFERS];

    /* the first valid byte when sod is raised */
    uint64_t s_byte[JUESMBUF_XFERS];

    /* end of data flag */
    char     eod[JUESMBUF_XFERS];

    /* the last valid buffer when sod is raised */
    uint64_t e_buf[JUESMBUF_XFERS];

    /* the last valid byte when sod is raised */
    uint64_t e_byte[JUESMBUF_XFERS];

    /* CUDA device upon which buffers may reside, -1 for host */
    int      on_device_id;

    /* Atomic counters replacing FULL and CLEAR System V semaphores.
       One pair per reader. Writer increments full_count on data ready;
       readers decrement full_count when consuming. Readers increment
       clear_count when buffers are freed; writer decrements all readers'
       clear_count before reusing a buffer slot.
       Accessed exclusively through GCC __atomic_* builtins. */
    int full_count[JUESMBUF_READERS];
    int clear_count[JUESMBUF_READERS];
} ipcsync_t;

#ifdef __cplusplus
}
#endif

#endif /* __JUESMBUF_IPCSYNC_H */
