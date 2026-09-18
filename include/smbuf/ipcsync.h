#ifndef __JUESMBUF_IPCSYNC_H
#define __JUESMBUF_IPCSYNC_H

/* ************************************************************************

   ipcsync_t - shared memory layout for the ring buffer control structure.
   This struct resides in System V shared memory and MUST remain a
   C-compatible POD type for cross-process binary compatibility.

   Layout v2 (cache-line discipline). shm segments attach page-aligned,
   so a member's offset determines its cache line. All per-block hot
   state leads the struct:

     - one ipcreader_t line per reader slot: everything reader i touches
       once per block (.full ticket from the writer, .clear ticket back
       to the writer, ring position). Different readers never share a
       line, so cross-socket traffic is exactly the intended message
       traffic, with no false sharing between readers.
     - w_notify on its own line (writer bumps, viewers poll).
     - the writer's counters on their own line.

   The trailing cold fields (identity, geometry, SOD/EOD descriptors)
   are touched only at connect/disconnect/SOD/EOD.

   LAYOUT VERSION 2: incompatible with rings created by v1 libraries —
   destroy and recreate them (dada_db -d, or dada_cleanup).

   ************************************************************************ */

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define JUESMBUF_XFERS 8   /* total transfers in buffer */
#define JUESMBUF_READERS 8 /* maximum number of readers */

#define JUESMBUF_CACHELINE 64 /* matches x86-64; only wastes shm if larger */

/* Semaphore indices for connection semaphore array */
#define JUESMBUF_CONN_NSEM 2 /* total number of connection semaphores */
#define JUESMBUF_DATA_NSEM 5 /* total number of data semaphores */

#define JUESMBUF_WRITE_SEM 0 /* semaphore locks writer status */
#define JUESMBUF_READ_SEM 1  /* semaphore locks reader (+clear) status */

/* Semaphore indices for data semaphore array.
   FULL (2) and CLEAR (3) replaced by the atomic tickets in ipcreader_t;
   indices kept for semaphore set sizing compatibility. */
#define JUESMBUF_SODACK_SEM 0      /* acknowledgement of start of data */
#define JUESMBUF_EODACK_SEM 1      /* acknowledgement of end of data */
#define JUESMBUF_FULL_SEM 2        /* [deprecated] now ipcreader_t.full */
#define JUESMBUF_CLEAR_SEM 3       /* [deprecated] now ipcreader_t.clear */
#define JUESMBUF_READER_CONN_SEM 4 /* reader connected semaphore */

typedef struct {
    int full;      /* data-ready tickets: writer increments, reader i
                      atomically decrements (was full_count[i]) */
    int clear;     /* reclaimed-slot tickets: reader i increments, writer
                      decrements before reusing a slot (was clear_count[i]) */
    uint64_t r_buf;  /* count of next buffer to read */
    uint64_t r_xfer; /* the current read transfer number */
    int r_state;     /* the state of the reader */

    /* pad out to exactly one cache line */
    char pad[JUESMBUF_CACHELINE - 2 * sizeof(int) - 2 * sizeof(uint64_t) -
             sizeof(int)];
} ipcreader_t;

typedef struct {
    /* ---- hot: per-reader lines (offset 0, so each is exactly one line) */
    ipcreader_t reader[JUESMBUF_READERS];

    /* ---- hot: writer -> viewer notification, own line.
       Bumped (with a futex wake) every time w_buf_curr advances; viewers
       sleep on it in bounded futex slices instead of polling. */
    int w_notify;
    char pad_notify[JUESMBUF_CACHELINE - sizeof(int)];

    /* ---- hot: writer line. Accessed once per block by the writer;
       w_buf_curr is snapshotted by readers/viewers at connect. */
    uint64_t w_buf_next; /* count of next buffer to write */
    uint64_t w_buf_curr; /* count of current buffer to write */
    int w_state;         /* the state of the writer */
    uint64_t w_xfer;     /* the current write transfer number */
    char pad_writer[JUESMBUF_CACHELINE - 2 * sizeof(uint64_t) -
                    sizeof(int) - sizeof(uint64_t)];

    /* ---- cold: identity and geometry (connect/disconnect only) ---- */
    key_t semkey_connect;                /* semaphore key for connecting */
    key_t semkey_data[JUESMBUF_READERS]; /* semaphore keys per reader */
    uint64_t nbufs;                      /* the number of buffers in the ring */
    uint64_t bufsz;                      /* the size of the buffers in the ring */
    unsigned n_readers;                  /* number of readers */
    int on_device_id;                    /* CUDA device, -1 for host */

    /* ---- cold: SOD/EOD transfer descriptors ---- */
    uint64_t s_buf[JUESMBUF_XFERS];  /* the first valid buffer when sod is raised */
    uint64_t s_byte[JUESMBUF_XFERS]; /* the first valid byte when sod is raised */
    char eod[JUESMBUF_XFERS];        /* end of data flag */
    uint64_t e_buf[JUESMBUF_XFERS];  /* the last valid buffer when sod is raised */
    uint64_t e_byte[JUESMBUF_XFERS]; /* the last valid byte when sod is raised */
} ipcsync_t;

#ifdef __cplusplus
}
#endif

#endif /* __JUESMBUF_IPCSYNC_H */
