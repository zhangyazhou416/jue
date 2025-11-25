#include <strings.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>

#include <time.h>
#include <sys/select.h>

#include "smbuf/ipcbuf.h"
#include "smbuf/ipcutil.h"

#ifdef HAVE_CUDA
#include "smbuf/ipcutil_cuda.h"
#endif

#define IPCBUF_DISCON  0 /* disconnected */
#define IPCBUF_VIEWER  1 /* connected */

#define IPCBUF_WRITER  2 /* one process that writes to the buffer(invalid write) */
#define IPCBUF_WRITING 3 /* start-of-data flag has been raised(vaild write) */
#define IPCBUF_WCHANGE 4 /* next operation will change writing state */

#define IPCBUF_READER  5 /* one process that reads from the buffer */
#define IPCBUF_READING 6 /* start-of-data flag has been raised */
#define IPCBUF_RSTOP   7 /* end-of-data flag has been raised */

#define IPCBUF_VIEWING 8 /* currently viewing */
#define IPCBUF_VSTOP   9 /* end-of-data while viewer */

// #define _DEBUG 1

/* start with some random key for all of the pieces */
static int key_increment  = 0x00010000;


/* *************************************************************** */
/*!
  creates the shared memory block that may be used as an ipcsync_t struct
  \param key the shared memory key
  \param flag the flags to pass to shmget
*/
int ipcsync_get(ipcbuf_t* id, key_t key, uint64_t nbufs, int flag)
{
    size_t required = sizeof(ipcsync_t) + sizeof(char) * nbufs + sizeof(key_t) * nbufs;

    if (!id) {
        fprintf(stderr, "ipcsync_get: invalid ipcbuf_t*\n");
        return -1;
    }

    id->sync = ipc_alloc(key, required, flag, &(id->syncid));
    if (id->sync == 0) {
        fprintf(stderr, "ipcsync_get: ipc_alloc error\n");
        return -1;
    }

    if (nbufs == 0)
        nbufs = id->sync->nbufs;

    id->count = (char*)(id->sync + 1);

#ifdef _DEBUG
    fprintf(stderr, "SYNC=%p COUNT=%p\n", id->sync, id->count);
#endif

    id->shmkey = (key_t*)(id->count + nbufs);
    id->state = IPCBUF_DISCON;
    id->viewbuf = 0;

    return 0;
}

int ipcbuf_get (ipcbuf_t* id, int flag, int n_readers)
{
    int retval = 0;
    ipcsync_t * sync = 0;

    if (!id) {
        fprintf (stderr, "ipcbuf_get: invalid ipcbuf_t*\n");
        return -1;
    }

    sync = id->sync;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get: semkey_connect=0x%x shmkey=0x%x\n",
                   sync->semkey_connect, id->shmkey[0]);
#endif

    // shared memory connection semaphores (IPCBUF_CONN_NSEM = 2, for reader and writer)
    id->semid_connect = semget(sync->semkey_connect, IPCBUF_CONN_NSEM, flag);

    if (id->semid_connect < 0) {
        fprintf (stderr, "ipcbuf_get: semget(0x%x, %d, 0x%x): %s\n",
                        sync->semkey_connect, IPCBUF_CONN_NSEM, flag, strerror(errno));
        retval = -1;
    }

#ifdef _DEBUG
  fprintf (stderr, "ipcbuf_get: semid=%d\n", id->semid_connect);
#endif

    // shared memory data semaphores
    id->semid_data = (int *)malloc(sizeof(int) * sync->n_readers);
    assert(id->semid_data != 0);

    for (uint64_t iread = 0; iread < sync->n_readers; ++iread) {
        id->semid_data[iread] = semget(sync->semkey_data[iread], IPCBUF_DATA_NSEM, flag);
        if (id->semid_data[iread] < 0) {
            fprintf (stderr, "ipcbuf_get: semget(0x%x, %d, 0x%x): %s\n",
                            sync->semkey_data[iread], IPCBUF_DATA_NSEM, flag, strerror(errno));
            retval = -1;
        }
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get: semid_data[%ld]=%d\n", iread, id->semid_data[iread]);
#endif
    }

    id->buffer = (char**) malloc (sizeof(char*) * sync->nbufs);
    assert (id->buffer != 0);
    id->shm_addr = (void**) malloc (sizeof(void*) * sync->nbufs);
    assert (id->shm_addr != 0);
    id->shmid = (int*) malloc (sizeof(int) * sync->nbufs);
    assert (id->shmid != 0);

    for (uint64_t ibuf = 0; ibuf < sync->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (sync->on_device_id >= 0) {
            id->buffer[ibuf] = ipc_alloc_cuda (id->shmkey[ibuf], sync->bufsz,
                flag, id->shmid + ibuf, &(id->shm_addr[ibuf]), sync->on_device_id);
        }
        else
#endif
        {
            id->buffer[ibuf] = ipc_alloc (id->shmkey[ibuf], sync->bufsz,
                flag, id->shmid + ibuf);
            id->shm_addr[ibuf] = id->buffer[ibuf];
        }
        if ( id->buffer[ibuf] == 0 ) {
            fprintf (stderr, "ipcbuf_get: ipc_alloc buffer[%ld] %s\n",
                            ibuf, strerror(errno));
            retval = -1;
            break;
        }
    }

    return retval;
}

int ipcbuf_create (ipcbuf_t* id, key_t key, uint64_t nbufs, uint64_t bufsz, unsigned n_readers)
{
    return ipcbuf_create_work (id, key, nbufs, bufsz, n_readers, -1);
}

int ipcbuf_create_work (ipcbuf_t* id, key_t key, uint64_t nbufs, uint64_t bufsz, unsigned n_readers, int device_id)
{
    int flag = IPCUTIL_PERM | IPC_CREAT | IPC_EXCL;
    int retval = 0;

#ifdef _DEBUG
  fprintf (stderr, "ipcbuf_create: key=%d nbufs=%ld bufsz=%ld n_readers=%d\n",
                   key, nbufs, bufsz, n_readers);
#endif

    retval = ipcsync_get(id, key, nbufs, flag);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_create: ipcsync_get error\n");
        return -1;
    }

    id->sync->nbufs     = nbufs;
    id->sync->bufsz     = bufsz;
    id->sync->n_readers = n_readers;
#ifdef HAVE_CUDA
    id->sync->on_device_id = device_id;
#else
    id->sync->on_device_id = -1;
#endif

    for (uint64_t ibuf = 0; ibuf < IPCBUF_XFERS; ibuf++) {
        id->sync->s_buf  [ibuf] = 0;
        id->sync->s_byte [ibuf] = 0;
        id->sync->e_buf  [ibuf] = 0;
        id->sync->e_byte [ibuf] = 0;
        id->sync->eod    [ibuf] = 1;
    }

    // set semkey for access control to shared memory
    key += key_increment;
    id->sync->semkey_connect = key;

    // set semkey for each reader
    for (uint64_t iread = 0; iread < IPCBUF_READERS; ++iread) {
        key += key_increment;
        id->sync->semkey_data[iread] = key;
    }

    for (uint64_t ibuf = 0; ibuf < nbufs; ++ibuf) {
        id->count[ibuf] = 0;
        key += key_increment;
        id->shmkey[ibuf] = key;
    }

    id->sync->w_buf_curr = 0;
    id->sync->w_buf_next = 0;
    id->sync->w_xfer = 0;
    id->sync->w_state = IPCBUF_DISCON;

    for (uint64_t iread = 0; iread < IPCBUF_READERS; ++iread) {
        id->sync->r_bufs[iread] = 0;
        id->sync->r_xfers[iread] = 0;
        id->sync->r_states[iread] = IPCBUF_DISCON;
    }

    id->buffer      = 0;
    id->viewbuf     = 0;
    id->xfer        = 0;
    id->soclock_buf = 0;
    id->iread       = -1;

    retval = ipcbuf_get(id, flag, n_readers);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_create: ipcbuf_get error\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_create: syncid=%d semid=%d\n",
                   id->syncid, id->semid_connect);
#endif

    // ready to be locked by writer and reader processes
    retval = ipc_semop(id->semid_connect, IPCBUF_WRITE, 1, 0);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_create: error incrementing IPCBUF_WRITE\n");
        return -1;
    }

    retval = ipc_semop(id->semid_connect, IPCBUF_READ, id->sync->n_readers, 0);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_create: error incrementing IPCBUF_READ\n");
        return -1;
    }

    // ready for writer to decrement when it needs to set SOD/EOD
    for (uint64_t iread = 0; iread < n_readers; ++iread) {
        retval = ipc_semop(id->semid_data[iread], IPCBUF_SODACK, IPCBUF_XFERS, 0);
        if (retval < 0) {
            fprintf (stderr, "ipcbuf_create: error incrementing IPCBUF_SODACK for reader %ld \n", iread);
            return -1;
        }

        retval = ipc_semop(id->semid_data[iread], IPCBUF_EODACK, IPCBUF_XFERS, 0);
        if (retval < 0) {
            fprintf (stderr, "ipcbuf_create: error incrementing IPCBUF_EODACK for reader %ld \n", iread);
            return -1;
        }

        retval = ipc_semop(id->semid_data[iread], IPCBUF_READER_CONN, 1, 0);
        if (retval < 0) {
            fprintf (stderr, "ipcbuf_create: error incrementing IPCBUF_READER_CONN for reader %ld \n", iread);
            return -1;
        }
    }

    id->state = IPCBUF_VIEWER;
    return 0;
}

int ipcbuf_connect(ipcbuf_t *id, key_t key)
{
    int flag = IPCUTIL_PERM;
    int retval = 0;

    retval = ipcsync_get(id, key, 0, flag);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_connect: ipcsync_get error\n");
        return -1;  
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_connect: key=0x%x nbufs=%ld bufsz=%ld\n",
                    key, id->sync->nbufs, id->sync->bufsz);
#endif

    id->buffer = 0;

    // we are connecting, so do not create
    retval = ipcbuf_get(id, flag, -1);
    if (retval < 0) {
        fprintf (stderr, "ipcbuf_connect: ipcbuf_get error\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_connect: syncid=%d semid_connect=%d\n",
                   id->syncid, id->semid_connect);
#endif

    id->state = IPCBUF_VIEWER;
    return 0;
}

int ipcbuf_disconnect(ipcbuf_t* id)
{
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_disconnect: iread=%d\n", id->iread);
#endif

    if (!id) {
        fprintf (stderr, "ipcbuf_disconnect: invalid ipcbuf_t\n");
        return -1;
    }

    for (uint64_t ibuf = 0; ibuf < id->sync->nbufs; ++ibuf) {
#ifdef HAVE_CUDA
        if (id->sync->on_device_id >= 0) {
            if (id->buffer[ibuf]) {
                if (id->buffer[ibuf]) {
                    if (ipc_disconnect_cuda(id->buffer[ibuf]) < 0) {
                        fprintf (stderr, "ipc_disconnect_cuda failed on buffer[%lu]\n", ibuf);
                    }
                }
                if (id->shm_addr[ibuf] && shmdt (id->shm_addr[ibuf]) < 0) {
                    fprintf (stderr, "ipcbuf_disconnect: shmdt(shm_addr[%lu]) failed\n", ibuf);
                    perror ("ipcbuf_disconnect: shmdt(buffer)");
                }
            }
        }
        else
#endif
        {
            if (id->buffer[ibuf] && shmdt (id->buffer[ibuf]) < 0)
                perror ("ipcbuf_disconnect: shmdt(buffer)");
        } 
    }

    if (id->buffer)
        free (id->buffer);
    id->buffer = 0;
    if (id->shm_addr)
        free (id->shm_addr);
    id->shm_addr = 0;
    if (id->shmid)
        free (id->shmid);
    id->shmid = 0;
    if (id->semid_data)
        free (id->semid_data);
    id->semid_data = 0;

    if (id->sync && shmdt (id->sync) < 0)
        perror ("ipcbuf_disconnect: shmdt(sync)");

    id->sync = 0;

    id->state = IPCBUF_DISCON;
    id->iread = -1;

    return 0;
}

int ipcbuf_destroy (ipcbuf_t* id)
{
    if (!id) {
        fprintf (stderr, "ipcbuf_destroy: invalid ipcbuf_t\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_destroy: semid_connect=%d\n", id->semid_connect);
#endif

    for (uint64_t iread = 0; iread < id->sync->n_readers; iread++) {
        if (id->semid_data[iread]>-1 && semctl (id->semid_data[iread], 0, IPC_RMID) < 0)
            perror ("ipcbuf_destroy: semctl");
        id->semid_data[iread] = -1;
    }

    for (uint64_t ibuf = 0; ibuf < id->sync->nbufs; ++ibuf) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_destroy: id[%ld]=%x\n", ibuf, id->shmid[ibuf]);
#endif  

#ifdef HAVE_CUDA
        if (id->sync->on_device_id >= 0) {
            // free the CUDA memory allocation stored in id->buffer[ibuf]
            ipc_dealloc_cuda(id->buffer[ibuf], id->sync->on_device_id);

            // detach from the shared memory segment stored in id->shd_addr[ibuf]
            if (id->shm_addr[ibuf] && shmdt (id->shm_addr[ibuf]) < 0)
                perror ("ipcbuf_destroy: shmdt(buffer)");
        }
        else
#endif
        {
            // detach from the shared memory segment stored in id->buffer
            if (id->buffer[ibuf] && shmdt(id->buffer[ibuf]) < 0) 
                perror("ipcbuf_destory: shmdt(buffer)");
        }

        if (id->buffer[ibuf])
            id->buffer[ibuf] = 0;

        if (id->shmid[ibuf]>-1 && shmctl (id->shmid[ibuf], IPC_RMID, 0) < 0)
            perror ("ipcbuf_destroy: buf shmctl");
    }

    if (id->buffer)
        free (id->buffer);
    id->buffer = 0;
    if (id->shmid)
        free (id->shmid);
    id->shmid = 0;
    if (id->semid_data)
        free (id->semid_data);
    id->semid_data = 0;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_destroy: syncid=%d\n", id->syncid);
#endif

    if (id->sync && shmdt (id->sync) < 0)
        perror ("ipcbuf_destroy: shmdt(sync)");
    if (id->syncid>-1 && shmctl (id->syncid, IPC_RMID, 0) < 0)
        perror ("ipcbuf_destroy: sync shmctl");

    id->sync = 0;
    id->syncid = -1;

    return 0;
}

int ipcbuf_lock_write(ipcbuf_t* id)
{
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_write: id->state=%s\n", ipcbuf_get_state_name(id->state));
#endif

    if (id->state != IPCBUF_VIEWER) {
        fprintf (stderr, "ipcbuf_lock_write: not connected\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_write: decrement WRITE=%d addr=%p\n",
            semctl (id->semid_connect, IPCBUF_WRITE, GETVAL), id);
#endif

    // decrement the write semaphore (only one can)
    if (ipc_semop(id->semid_connect, IPCBUF_WRITE, -1, SEM_UNDO) < 0) {
        fprintf (stderr, "ipcbuf_lock_write: error decrement IPCBUF_WRITE\n");
        return -1;
    }

    /* WCHANGE is a special state that means the process will change;
       WRITING state on the first call to get_next_write */
    
    // 
    if (id->sync->w_state == IPCBUF_DISCON) {
        id->state = IPCBUF_WCHANGE;
    } else {
        id->state = IPCBUF_WRITING;
    }

    id->sync->w_state = id->state;
    id->xfer = id->sync->w_xfer % IPCBUF_XFERS;

    return 0;
}

int ipcbuf_unlock_write(ipcbuf_t *id)
{
    if (!ipcbuf_is_writer (id)) {
        fprintf (stderr, "ipcbuf_unlock_write: state != WRITER\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_unlock_write: increment WRITE=%d\n",
                   semctl (id->semid_connect, IPCBUF_WRITE, GETVAL));
#endif

    if (ipc_semop(id->semid_connect, IPCBUF_WRITE, 1, SEM_UNDO) < 0) {
        fprintf (stderr, "ipcbuf_unlock_write: error increment IPCBUF_WRITE\n");
        return -1;
    }

    id->state = IPCBUF_VIEWER;
    id->sync->w_state = IPCBUF_DISCON;

    return 0;
}

int ipcbuf_disable_sod(ipcbuf_t* id)
{
    if (id->state != IPCBUF_WCHANGE) {
        fprintf (stderr, "ipcbuf_disable_sod: not able to change writing state\n");
        return -1;
    }

    id->state = IPCBUF_WRITER;
    id->sync->w_state = IPCBUF_WRITER;

    return 0;
}

int ipcbuf_enable_eod(ipcbuf_t* id)
{
    if (id->state != IPCBUF_WRITING) {
        fprintf (stderr, "ipcbuf_enable_eod: not writing\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_eod: setting state=IPCBUF_WCHANGE\n");
#endif

    id->state = IPCBUF_WCHANGE;
    id->sync->w_state = IPCBUF_WCHANGE;

    return 0;
}

uint64_t ipcbuf_get_sod_minbuf(ipcbuf_t* id)
{
    ipcsync_t* sync = id->sync;

    /* Since we may have multiple transfers, the minimum sod will be relative
      to the first buffer we clocked data onto */
    
    uint64_t new_bufs_written = sync->w_buf_next - id->soclock_buf;

    if (new_bufs_written < sync->nbufs)
        return id->soclock_buf;
    else
        return sync->w_buf_next - sync->nbufs + 1;
}

/*
start buf should be the buffer to begin on, and should be aware of previously filled bufs, filled within
the same observation or from a previous observation
*/
int ipcbuf_enable_sod (ipcbuf_t* id, uint64_t start_buf, uint64_t start_byte)
{
    ipcsync_t* sync = id->sync;
    uint64_t ibuf = 0;

    /* must be the designated writer, but not writing */
    if (id->state != IPCBUF_WRITER && id->state != IPCBUF_WCHANGE) {
        fprintf (stderr, "ipcbuf_enable_sod: not writer state=%d\n", id->state);
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_sod: start buf=%ld w_buf_curr=%ld w_buf_next=%ld\n",
                   start_buf, sync->w_buf_curr, sync->w_buf_next);
#endif

    /* start_buf must be less than or equal to the number of buffers
      written, or partially written */
    if (start_buf > sync->w_buf_next) {
        fprintf (stderr, "ipcbuf_enable_sod: start_buf=%ld > w_buf_next=%ld\n",
            start_buf, sync->w_buf_next);
        return -1;
    }

    if (start_buf < ipcbuf_get_sod_minbuf (id)) {
        fprintf (stderr,"ipcbuf_enable_sod: start_buf=%ld < start_min=%ld\n",
            start_buf, ipcbuf_get_sod_minbuf (id));
        return -1;
    }

    /* start_byte must be less than or equal to the size of the buffer */
    if (start_byte > sync->bufsz) {
        fprintf (stderr,"ipcbuf_enable_sod: start_byte=%ld > bufsz=%ld\n",
            start_byte, sync->bufsz);
        return -1;
    }

    for (uint64_t iread = 0; iread < sync->n_readers; iread++) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_enable_sod: decrement SODACK[%ld]=%d\n",
                        iread, semctl (id->semid_data[iread], IPCBUF_SODACK, GETVAL));
#endif
        /* decrement the start-of-data acknowledgement semaphore */
        if (ipc_semop (id->semid_data[iread], IPCBUF_SODACK, -1, 0) < 0) {
            fprintf (stderr, "ipcbuf_enable_sod: error decrement SODACK[%ld]\n", iread);
            return -1;
        }
    }

    id->xfer = sync->w_xfer % IPCBUF_XFERS;

    sync->s_buf  [id->xfer] = start_buf;
    sync->s_byte [id->xfer] = start_byte;

    /* changed by AJ to fix a bug where a reader is still reading this xfer
    * and the writer wants to start writing to it... */
    if (sync->w_buf_curr == 0)
        sync->eod [id->xfer] = 0;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_sod: xfer=%ld start buf=%ld byte=%ld\n", sync->w_xfer,
                   sync->s_buf[id->xfer], sync->s_byte[id->xfer]);
#endif

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_sod: w_buf_curr=%ld w_buf_next=%ld\n", sync->w_buf_curr, sync->w_buf_next);
#endif

    for (uint64_t ibufs = sync->s_buf[id->xfer]; ibufs < sync->w_buf_curr; ++ibufs) {
        ibuf = ibufs % sync->nbufs;
        id->count[ibuf] ++;
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_enable_sod: count[%ld]=%u\n",
            ibuf, id->count[ibuf]);
#endif
    }

    uint64_t new_bufs = sync->w_buf_curr - sync->s_buf[id->xfer];

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_sod: new_bufs=%ld\n", new_bufs);
#endif

    id->state = IPCBUF_WRITING;
    id->sync->w_state = IPCBUF_WRITING;

    for (uint64_t iread = 0; iread < sync->n_readers; ++iread) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_enable_sod: increment FULL[%ld]=%d by %ld\n",
            iread,semctl (id->semid_data[iread], IPCBUF_FULL, GETVAL), new_bufs);
#endif
         /* increment the buffers written semaphore */
        if (new_bufs && ipc_semop (id->semid_data[iread], IPCBUF_FULL, new_bufs, 0) < 0) {
            fprintf (stderr, "ipcbuf_enable_sod: error increment FULL\n");
            return -1;
        }
    }
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_enable_sod: done\n");
#endif

    return 0;
}

char * ipcbuf_get_next_write(ipcbuf_t* id)
{
    ipcsync_t *sync = id->sync;
    
     /* must be the designated writer */
    if (!ipcbuf_is_writer(id)) {
        fprintf (stderr, "ipcbuf_get_next_write: process is not writer\n");
        return NULL;
    }

    // Changing from WRITER to WRITING
    if (id->state == IPCBUF_WCHANGE) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_write: WCHANGE->WRITING enable_sod"
            " w_buf=%ld\n", id->sync->w_buf_curr);
#endif 
        if (ipcbuf_enable_sod(id, id->sync->w_buf_curr, 0) < 0) {
            fprintf (stderr, "ipcbuf_get_next_write: ipcbuf_enable_sod error\n");
            return NULL;
        }
    }

    /* get the buffer number of the next empty buffer to write */
    uint64_t ibuf = sync->w_buf_next % sync->nbufs;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_write: ibuf=%ld\n", ibuf);
#endif

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_write: id->count[%ld]=%d\n", ibuf, id->count[ibuf]);
#endif

  while (id->count[ibuf])
  {
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_write: count[%ld]=%u\n",
                     ibuf, id->count[ibuf]);
#endif
    /* decrement the buffers read semaphore */
    for (uint64_t iread = 0; iread < sync->n_readers; ++iread) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_write: decrement CLEAR=%d\n",
                       semctl (id->semid_data[iread], IPCBUF_CLEAR, GETVAL));
#endif
        if (ipc_semop (id->semid_data[iread], IPCBUF_CLEAR, -1, 0) < 0) {
            fprintf (stderr, "ipcbuf_get_next_write: error decrement CLEAR\n");
            return NULL;
        }
    }

    id->count[ibuf] --;
  }

    /* increment the next write buffer count */
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_write: incrementing sync->w_buf_next\n");
#endif
    sync->w_buf_next++;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_write: returning %p\n", id->buffer[ibuf]);
#endif
    return id->buffer[ibuf];
}

void float_sleep (float seconds)
{
    struct timeval t ;
    t.tv_sec = seconds;
    seconds -= t.tv_sec;
    t.tv_usec = seconds * 1e6;
    select (0, 0, 0, 0, &t) ;
}


/* memset the contents of the next write buffer to zero, after it has been marked cleared */
int ipcbuf_zero_next_write(ipcbuf_t *id)
{
    ipcsync_t* sync = id->sync;

    /* must be the designated writer */
    if (!ipcbuf_is_writer(id)) {
        fprintf (stderr, "ipcbuf_get_next_write: process is not writer\n");
        return -1;
    }

    // get the next buffer to be written
    uint64_t next_buf = (sync->w_buf_next) % sync->nbufs;

    char have_cleared = 0;
    while(!have_cleared) {
        // check that each reader has 1 clear buffer at least
        for(unsigned iread = 0; iread < sync->n_readers; ++iread) {
            if (semctl(id->semid_data[iread], IPCBUF_CLEAR, GETVAL) == 0) {
                have_cleared = 0;
            }
        }
        if (!have_cleared) {
            float_sleep(0.01);
        }
    }

#ifdef HAVE_CUDA
    if (id->sync->on_device_id >= 0) {
        ipc_zero_buffer_cuda(id->buffer[next_buf], id->sync->bufsz);
    }
    else
#endif
    {
        bzero(id->buffer[next_buf], id->sync->bufsz);
    }

    return 0;
}

int ipcbuf_mark_filled(ipcbuf_t * id, uint64_t nbytes)
{
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_mark_filled(%lu) w_buf_curr=%lu w_buf_next=%lu state=%s\n", 
        nbytes, id->sync->w_buf_curr, id->sync->w_buf_next, ipcbuf_get_state_name(id->state));
#endif

    /* must be the designated writer */
    if (!ipcbuf_is_writer(id)) {
        fprintf (stderr, "ipcbuf_mark_filled: process is not writer\n");
        return -1;
    }

    // increment the buffers written semaphore only if WRITER
    if (id->state == IPCBUF_WRITER) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_mark_filled: incrementing id->sync->w_buf_curr=%lu\n", id->sync->w_buf_curr);
#endif
        id->sync->w_buf_curr ++;
        return 0;
    }

    // end of a transfers, mark end of data on this transfer
    if (id->state == IPCBUF_WCHANGE || nbytes < id->sync->bufsz) {
#ifdef _DEBUG
        if (id->state == IPCBUF_WCHANGE)
            fprintf (stderr, "ipcbuf_mark_filled: end xfer #%ld->%ld\n",
                        id->sync->w_xfer, id->xfer);
#endif

        for (unsigned iread = 0; iread < id->sync->n_readers; ++iread) {
#ifdef _DEBUG
            fprintf (stderr, "ipcbuf_mark_filled: decrement EODACK=%d\n",
                       semctl (id->semid_data[iread], IPCBUF_EODACK, GETVAL));
#endif

            if (ipc_semop (id->semid_data[iread], IPCBUF_EODACK, -1, 0) < 0) {
                fprintf (stderr, "ipcbuf_mark_filled: error decrementing EODACK\n");
                return -1;
            }
        }


        id->sync->e_buf  [id->xfer] = id->sync->w_buf_curr;
        id->sync->e_byte [id->xfer] = nbytes;
        id->sync->eod    [id->xfer] = 1;

#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_mark_filled: end buf=%ld byte=%ld\n",
                       id->sync->e_buf[id->xfer], id->sync->e_byte[id->xfer]);
#endif

        id->sync->w_xfer++;
        id->xfer = id->sync->w_xfer % IPCBUF_XFERS;

        id->state = IPCBUF_WRITER;
        id->sync->w_state = IPCBUF_WRITER;

        // corner case where EOD occurred on first byte of the block
        if (0 == nbytes) {
            //open the next write buffer which will be immediately closed
            ipcbuf_get_next_write(id);
        }
    }

    uint64_t ibuf = id->sync->w_buf_curr % id->sync->nbufs;
    
    id->count[ibuf]++;
    id->sync->w_buf_curr++;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_mark_filled: count[%ld]=%u w_buf_curr=%ld\n",
                   ibuf, id->count[ibuf], id->sync->w_buf_curr);
#endif

    for (unsigned iread = 0; iread < id->sync->n_readers; ++iread) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_mark_filled: increment FULL=%d\n",
                     semctl (id->semid_data[iread], IPCBUF_FULL, GETVAL));
#endif  
        if (ipc_semop(id->semid_data[iread], IPCBUF_FULL, 1, 0) < 0) {
            fprintf (stderr, "ipcbuf_mark_filled: error increment FULL\n");
            return -1;
        }
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_mark_filled DONE w_buf_curr=%lu w_buf_next=%lu\n", id->sync->w_buf_curr, id->sync->w_buf_next);
#endif

    return 0;
}

char ipcbuf_is_writer (ipcbuf_t* id)
{
    int who = id->state;
    return who == IPCBUF_WRITER || who == IPCBUF_WCHANGE || who == IPCBUF_WRITING;
}

char ipcbuf_is_writing (ipcbuf_t* id)
{
    return id->state == IPCBUF_WRITING;
}

char ipcbuf_is_wchange (ipcbuf_t* id)
{
    return id->state == IPCBUF_WCHANGE;
}

int ipcbuf_lock_read(ipcbuf_t* id)
{
    if (id->state != IPCBUF_VIEWER) {
        fprintf (stderr, "ipcbuf_lock_read: not connected\n");
        return -1;
    }

    if (id->iread != -1) {
        fprintf (stderr, "ipcbuf_lock_read: iread initialized unexpectedly\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_read: decrement READ=%d\n",
                   semctl (id->semid_connect, IPCBUF_READ, GETVAL));
#endif

    // decrement the read semaphore
    if (ipc_semop(id->semid_connect, IPCBUF_READ, -1, SEM_UNDO) < 0) {
        fprintf (stderr, "ipcbuf_lock_read: error decrement READ\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_read: reader status locked\n");
#endif

    /* determine the reader index based on reader state */
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_read: id->iread=%d\n", id->iread);
#endif

    // order the reader's based on xfer number
    uint64_t xfers_val [IPCBUF_READERS];
    unsigned xfers_pos [IPCBUF_READERS];
    for (unsigned ipos=0; ipos < id->sync->n_readers; ++ipos) {
        xfers_val[ipos] = UINT64_MAX;
        for (unsigned iread = 0; iread < id->sync->n_readers; ++iread) {
            if (id->sync->r_bufs[iread] < xfers_val[ipos]) {
                char used = 0;
                unsigned ipos2;
                for (ipos2=0; ipos2<ipos; ipos2++) {
                    if (xfers_pos[ipos2] == iread)
                        used=1;
                }
                if (!used) {
                    xfers_val[ipos] = id->sync->r_bufs[iread];
                    xfers_pos[ipos] = iread;
                }
            }
        }
    }

    for (unsigned iread = 0; (id->iread == -1) && (iread < id->sync->n_readers); ++iread) {
        unsigned oldest_iread = xfers_pos[iread];
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_lock_read: BEFORE decrement [%d] READER_CONN=%d\n",
            oldest_iread, semctl (id->semid_data[oldest_iread], IPCBUF_READER_CONN, GETVAL));
#endif
        // try to decrement the reader connected semaphore for this reader

        if (ipc_semop (id->semid_data[oldest_iread], IPCBUF_READER_CONN, -1, IPC_NOWAIT | SEM_UNDO) < 0){
            if (errno == EAGAIN) {
#ifdef _DEBUG
                fprintf (stderr, "ipcbuf_lock_read: skipping oldest_read=%d\n", oldest_iread);
#endif
            } else {
                fprintf (stderr, "ipcbuf_lock_read: error decrement READER_CONN\n");
                return -1;
            }
        } else {
            // we did decrement the READER_CONN, assign the iread
#ifdef _DEBUG
            fprintf (stderr, "ipcbuf_lock_read: assigning id->iread=%d\n", oldest_iread);
#endif
            id->iread = oldest_iread;
        }
    }

    if (id->iread == -1) {
        fprintf (stderr, "ipcbuf_lock_read: error could not find available read index\n");
        return -1;
    }

    // To facilitate a reader connecting to an XFER that already has start of data raised.
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_read: r_states[%d]=%d\n", id->iread, id->sync->r_states[id->iread]);
#endif

    if (id->sync->r_states[id->iread] == IPCBUF_DISCON)
        id->state = IPCBUF_READER;
    else
        id->state = IPCBUF_READING;
    id->sync->r_states[id->iread] = id->state;

    id->xfer = id->sync->r_xfers[id->iread] % IPCBUF_XFERS;

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_lock_read: xfer=%ld start buf=%ld byte=%ld\n", id->sync->r_xfers[id->iread],
           id->sync->s_buf[id->xfer], id->sync->s_byte[id->xfer]);
#endif

    return 0;
}

char ipcbuf_is_reader (ipcbuf_t* id)
{
    int who = id->state;
    return who==IPCBUF_READER || who==IPCBUF_READING || who==IPCBUF_RSTOP;
}

int ipcbuf_unlock_read(ipcbuf_t* id)
{
    if (!ipcbuf_is_reader(id)) {
        fprintf (stderr, "ipcbuf_unlock_read: state != READER\n");
        return -1;
    }

    if ((id->iread < 0) || (id->iread >= id->sync->n_readers)) {
        fprintf (stderr, "ipcbuf_lock_read: iread not initialized\n");
        return -1;
    }
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_unlock_read[%d]: increment READER_CONN=%d\n",
                   id->iread, semctl (id->semid_data[id->iread], IPCBUF_READER_CONN, GETVAL));
#endif

    if (ipc_semop (id->semid_data[id->iread], IPCBUF_READER_CONN, 1, SEM_UNDO) < 0) {
        fprintf (stderr, "ipcbuf_disconnect: error increment READER_CONN\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_unlock_read[%d]: increment READ=%d\n",
                   id->iread, semctl (id->semid_connect, IPCBUF_READ, GETVAL));
#endif

    if (ipc_semop(id->semid_connect, IPCBUF_READ, 1, SEM_UNDO) < 0) {
        fprintf (stderr, "ipcbuf_unlock_read: error increment READ\n");
        return -1;
    }

    id->state = IPCBUF_VIEWER;
    id->sync->r_states[id->iread] = IPCBUF_DISCON;

    // Records the start block number of the xfer
    id->sync->s_buf[id->xfer] = id->sync->r_bufs[id->iread];

#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_unlock_read[%d]: id->sync->r_states[%d]=%d\n",
                        id->iread, id->iread, id->sync->r_states[id->iread]);
#endif
    id->iread = -1;

    return 0;
}

char * ipcbuf_get_next_read_work(ipcbuf_t * id, uint64_t* bytes, int flag)
{
    uint64_t start_byte = 0;
    uint64_t ibuf = -1;
    unsigned iread = id->iread;

    if (ipcbuf_eod(id)) return NULL;

    if (ipcbuf_is_reader(id)) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_read: decrement[%d] FULL=%d\n", iread,
                     semctl (id->semid_data[iread], IPCBUF_FULL, GETVAL));
#endif
        if (ipc_semop(id->semid_data[iread], IPCBUF_FULL, -1, flag) < 0) {
            fprintf (stderr, "ipcbuf_get_next_read: error decrement FULL\n");
            return NULL;
        }
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_read: decrement[%d] FULL worked!\n", iread);
#endif

        if (id->state == IPCBUF_READER) {
            id->xfer = id->sync->r_xfers[iread] % IPCBUF_XFERS;

#ifdef _DEBUG
            fprintf (stderr, "ipcbuf_get_next_read: xfer=%ld start buf=%ld byte=%ld\n", 
                id->sync->r_xfers[iread], id->sync->s_buf[id->xfer], id->sync->s_byte[id->xfer]);
#endif

            id->state = IPCBUF_READING;
            id->sync->r_states[iread] = IPCBUF_READING;

            id->sync->r_bufs[iread] = id->sync->s_buf[id->xfer];
            start_byte = id->sync->s_byte[id->xfer];

#ifdef _DEBUG
            fprintf (stderr, "ipcbuf_get_next_read: increment SODACK=%d\n",
                     semctl (id->semid_data[iread], IPCBUF_SODACK, GETVAL));
#endif

            /* increment the start-of-data acknowledgement semaphore */
            if (ipc_semop (id->semid_data[iread], IPCBUF_SODACK, 1, flag) < 0) {
                fprintf (stderr, "ipcbuf_get_next_read: error increment SODACK\n");
                return NULL;
            }
        }
        ibuf = id->sync->r_bufs[iread];

    } else {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_read: not reader\n");
#endif
        iread = 0;
        if (id->state == IPCBUF_VIEWER) {
#ifdef _DEBUG
            fprintf (stderr, "ipcbuf_get_next_read: start viewing xfer=%ld start buf=%ld byte=%ld\n", 
                id->sync->r_xfers[iread], id->sync->s_buf[id->xfer], id->sync->s_byte[id->xfer]);
#endif
            id->xfer = id->sync->r_xfers[iread] % IPCBUF_XFERS;
            id->state = IPCBUF_VIEWING;

            id->viewbuf = id->sync->s_buf[id->xfer];
            start_byte = id->sync->s_byte[id->xfer];   
            /*
            In the following, the viewer seeks to the end of data.
            This is probably the best default behaviour for most monitors,
            which should present the most current data.

            It is also necessary for proper behaviour of the dada_hdu class.
            The header block is never closed; the xfer is always 0 and each
            new transfer is simply a step forward in the ring buffer.
            Therefore, if a viewer always takes the first buffer of the
            current transfer (as above), then it will be reading out-of-date
            header information.  The following lines correct this problem.

            Willem van Straten - 22 Oct 2008
            */
            if (id->sync->w_buf_curr > id->viewbuf + 1) {
#ifdef _DEBUG
                fprintf (stderr, "ipcbuf_get_next_read: viewer seek to end of data\n");
#endif
                id->viewbuf = id->sync->w_buf_curr - 1;
                start_byte = 0;
            }
        }
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_read: sync->w_buf_curr=%ld id->viewbuf=%ld\n",
            id->sync->w_buf_curr, id->viewbuf);
#endif
        /* Viewers wait until w_buf_curr is incremented without semaphore operations */
        while (id->sync->w_buf_curr <= id->viewbuf) {
    #ifdef _DEBUG
            fprintf (stderr, "ipcbuf_get_next_read: sync->eod[%ld]=%d sync->r_bufs[%d]=%ld sync->e_buf[%ld]=%ld\n",
                            id->xfer, id->sync->eod[id->xfer], iread, id->sync->r_bufs[iread], 
                            id->xfer, id->sync->e_buf[id->xfer]);
    #endif

            // AJ added: sync->r_bufs[iread] to ensure that a buffer has been read by a reader
            if (id->sync->eod[id->xfer] && id->sync->r_bufs[iread] && id->sync->r_bufs[iread] == id->sync->e_buf[id->xfer]) {
                id->state = IPCBUF_VSTOP;
                break;
            }

            float_sleep (0.1);
        }

        if (id->viewbuf + id->sync->nbufs < id->sync->w_buf_curr) {
            id->viewbuf = id->sync->w_buf_curr - id->sync->nbufs + 1;
        }
        
        ibuf = id->viewbuf;
        id->viewbuf ++;
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_get_next_read: ibuf=%ld\n", ibuf);
#endif

    }
    ibuf %= id->sync->nbufs;

    if (bytes) {
        if (id->sync->eod[id->xfer] && id->sync->r_bufs[iread] == id->sync->e_buf[id->xfer]) {
            *bytes = id->sync->e_byte[id->xfer] - start_byte;
        } else {
            *bytes = id->sync->bufsz - start_byte;
        }
    }
#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_read: returning ptr=%p + %lu\n",
           (void *) (id->buffer[ibuf]), start_byte);
#endif

    return id->buffer[ibuf] + start_byte;
}

char* ipcbuf_get_next_read (ipcbuf_t* id, uint64_t* bytes)
{   
    return ipcbuf_get_next_read_work (id, bytes, 0);
}

char* ipcbuf_get_next_readable(ipcbuf_t* id, uint64_t* bytes, char *interrupt)
{
    uint64_t ibuf = 0;
    uint64_t start_byte = 0;

    if (ipcbuf_eod(id))
        return NULL;

    // only supports viewers
    if (id->state != IPCBUF_VIEWER && id->state != IPCBUF_VIEWING) {
        fprintf(stderr, "ipcbuf_get_next_readable: was not a viewer\n");
        return NULL;
    }

    int iread = 0;

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_get_next_readable: start viewing xfer=%ld start buf=%ld byte=%ld\n", 
            id->sync->r_xfers[iread], id->sync->s_buf[id->xfer], id->sync->s_byte[id->xfer]);
#endif

    id->xfer = id->sync->r_xfers[iread] % IPCBUF_XFERS;

#ifdef _DEBUG
      fprintf (stderr, "ipcbuf_get_next_readable: xfer=%ld start buf=%ld byte=%ld\n", 
            id->sync->r_xfers[iread], id->sync->s_buf[id->xfer], id->sync->s_byte[id->xfer]);
#endif

    id->viewbuf = id->sync->s_buf[id->xfer];
    start_byte = id->sync->s_byte[id->xfer];

    // the viewbuf is the current r_buf, lowest of all readers
    id->viewbuf = id->sync->r_bufs[iread];
    for (unsigned iread = 1; iread < id->sync->n_readers; ++iread) {
        if (id->sync->r_bufs[iread] < id->viewbuf) {
            id->viewbuf = id->sync->r_bufs[iread];
        }
    }

#ifdef _DEBUG
    fprintf(stderr, "ipcbuf_get_next_readable: id->viewbuf=%lu sync->w_buf_curr=%lu\n", 
        id->viewbuf, id->sync->w_buf_curr);
#endif

    // Viewers wait until w_buf_curr is incremented without semaphore operations beyond the current viewbuf
    while (id->sync->w_buf_curr <= id->viewbuf) {
#ifdef _DEBUG
        fprintf(stderr, "ipcbuf_get_next_readable: sync->w_buf_curr=%lu sync->eod[%ld]=%d sync->r_bufs[%d]=%ld sync->e_buf[%ld]=%ld\n",
                        id->sync->w_buf_curr, id->xfer, id->sync->eod[id->xfer], 
                        iread, id->sync->r_bufs[iread], id->xfer, id->sync->e_buf[id->xfer]);
#endif
        if (*interrupt) {
            return NULL;
        }

        float_sleep(0.1);
    }

    id->state = IPCBUF_VIEWING;
    ibuf = id->viewbuf % id->sync->nbufs;

    // compute the number of bytes available
    if (bytes) {
        // if EOD is true for the XFER and the read buffer is equal to the end buffer,
        if (id->sync->eod[id->xfer] && id->sync->r_bufs[iread] == id->sync->e_buf[id->xfer]) {
#ifdef _DEBUG
            fprintf(stderr, "ipcbuf_get_next_readable: xfer=%d EOD=true and r_buf="
                        "%ld == e_buf=%ld\n", (int)id->xfer,
                        id->sync->r_bufs[iread], id->sync->e_buf[id->xfer]);
 #endif
            *bytes = id->sync->e_byte[id->xfer] - start_byte;
        }
        else
            *bytes = id->sync->bufsz - start_byte;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_get_next_readable: returning ptr=%p + %lu bytes=%lu\n",
           (void *) (id->buffer[ibuf]), start_byte, *bytes);
#endif

    return id->buffer[ibuf] + start_byte;
}

int ipcbuf_mark_cleared(ipcbuf_t *id) 
{
    if (!id) {
        fprintf (stderr, "ipcbuf_mark_cleared: no ipcbuf!\n");
        return -1;
    }

    if (id->state != IPCBUF_READING) {
        fprintf (stderr, "ipcbuf_mark_cleared: not reading\n");
        return -1;
    }

#ifdef _DEBUG
    fprintf (stderr, "ipcbuf_mark_cleared: increment CLEAR=%d\n",
                   semctl (id->semid_data[id->iread], IPCBUF_CLEAR, GETVAL));
#endif

    if (ipc_semop(id->semid_data[id->iread], IPCBUF_CLEAR, 1, 0) < 0) {
        return -1;
    }

    if (id->sync->eod[id->xfer] && id->sync->r_bufs[id->iread] == id->sync->e_buf[id->xfer]) {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_mark_cleared: increment EODACK=%d; CLEAR=%d\n",
                        semctl (id->semid_data[id->iread], IPCBUF_EODACK, GETVAL),
                        semctl (id->semid_data[id->iread], IPCBUF_CLEAR, GETVAL));
#endif

        id->state = IPCBUF_RSTOP;
        id->sync->r_states[id->iread] = IPCBUF_RSTOP;

        id->sync->r_xfers[id->iread] ++;
        id->xfer = id->sync->r_xfers[id->iread] % IPCBUF_XFERS;

        if (ipc_semop (id->semid_data[id->iread], IPCBUF_EODACK, 1, 0) < 0) {
            fprintf (stderr, "ipcbuf_mark_cleared: error incrementing EODACK\n");
            return -1;
        }
    } else {
#ifdef _DEBUG
        fprintf (stderr, "ipcbuf_mark_cleared: increment r_buf=%ld\n",
                id->sync->r_bufs[id->iread]);
#endif
        id->sync->r_bufs[id->iread] ++;
    }

    return 0;
}

int ipcbuf_eod (ipcbuf_t* id)
{
    if (!id) {
        fprintf (stderr, "ipcbuf_eod: invalid ipcbuf_t*\n");
        return -1;
    }

    return (id->state == IPCBUF_RSTOP) || (id->state == IPCBUF_VSTOP);
}

uint64_t ipcbuf_get_nbufs (ipcbuf_t* id)
{
    return id->sync->nbufs;
}

uint64_t ipcbuf_get_bufsz (ipcbuf_t* id)
{
    return id->sync->bufsz;
}

uint64_t ipcbuf_tell (ipcbuf_t* id, uint64_t bufnum)
{
    ipcsync_t* sync = id->sync;

#ifdef _DEBUG
    fprintf (stderr,
           "ipcbuf_tell: bufnum=%lu xfer=%lu, s_buf=%lu s_byte=%lu\n",
           bufnum, id->xfer, sync->s_buf[id->xfer], sync->s_byte[id->xfer]);
#endif

    if (bufnum <= sync->s_buf[id->xfer])
        return 0;

    bufnum -= sync->s_buf[id->xfer];

    return bufnum*sync->bufsz - sync->s_byte[id->xfer];
}

int64_t ipcbuf_tell_write (ipcbuf_t* id)
{
    if (ipcbuf_eod (id))
        return -1;

    if (!ipcbuf_is_writer (id))
        return -1;

    return ipcbuf_tell (id, id->sync->w_buf_curr);
}

int64_t ipcbuf_tell_read (ipcbuf_t* id)
{
    if (ipcbuf_eod (id))
        return -1;

    if (id->state == IPCBUF_READING)
        return ipcbuf_tell (id, id->sync->r_bufs[id->iread]);
    else if (id->state == IPCBUF_VIEWING)
        return ipcbuf_tell (id, id->viewbuf);
    else
        return 0;
}

const char * ipcbuf_get_state_name(int state)
{
    if (state == IPCBUF_DISCON)
        return "DISCON";
    else if (state == IPCBUF_WCHANGE)
        return "WCHANGE";
    else if (state == IPCBUF_VIEWER)
        return "VIEWER";
    else if (state == IPCBUF_WRITER)
        return "WRITER";
    else if (state == IPCBUF_WRITING)
        return "WRITING";
    else if (state == IPCBUF_WCHANGE)
        return "WCHANGE";
    else if (state == IPCBUF_READER)
        return "READER";
    else if (state == IPCBUF_READING)
        return "READING";
    else if (state == IPCBUF_RSTOP)
        return "RSTOP";
    else if (state == IPCBUF_VIEWING)
        return "VIEWING";
    else if (state == IPCBUF_VSTOP)
        return "VSTOP";
    else 
        return "UNKONWN";
}