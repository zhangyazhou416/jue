/***************************************************************************
 *
 *    dada_speed - measure end-to-end throughput of a DADA ring pair.
 *
 *    The parent creates a header+data ring pair, opens the writer, then
 *    forks N reader children. The writer fills blocks for a fixed wall
 *    time (-t seconds); every reader consumes the full stream, verifies
 *    a per-block sequence number, and reports. Numbers:
 *
 *      fill = bytes / writer span            (producer ceiling: memcpy)
 *      e2e  = bytes / slowest reader span    (what a pipeline actually gets)
 *
 *    -s (skinny) skips the memcpy fill: the writer only stamps head/tail,
 *    isolating protocol+sync overhead from the memory-bandwidth ceiling.
 *    Sequence verification stays on in every mode: any misdelivery shows
 *    up as sequence errors instead of silent wrong numbers.
 *
 *    On exit the ring pair is destroyed; on crash, dada_cleanup <key>.
 *
 *    Licensed under the Academic Free License version 2.1
 *
 ****************************************************************************/

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "clients/datablock.h"
#include "clients/blockread.h"
#include "clients/blockwrite.h"

/* set by the signal handler; registered as the blocking-call interrupt */
static volatile sig_atomic_t quit = 0;
static volatile int quit_flag = 0;

static void signal_handler(int)
{
    quit = 1;
    quit_flag = 1;
}

/* monotonic seconds since an arbitrary epoch */
static double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
}

/* GiB / s, guarding against a zero span */
static double gibps(uint64_t bytes, double span)
{
    if (span <= 0.0)
        return 0.0;
    return double(bytes) / 1073741824.0 / span;
}

/* ring key shared with forked children through inherited memory */
static std::string g_key;

/* ------------------------------------------------------------------
   Reader child: consume the full stream until EOD, verifying each
   block's sequence number and tail byte, then send ReaderResult
   to the parent over a pipe.
   ------------------------------------------------------------------ */

struct ReaderResult
{
    double done_span; /* reader finish time relative to the shared t0 */
    uint64_t blocks;
    uint64_t bytes;
    int errors;
};

static void run_reader(int pipe_fd, double t0)
{
    ReaderResult res{0.0, 0, 0, 0};
    uint64_t expect = 1;
    uint64_t sink = 0;
    try {
        jue::DataBlockRead r(g_key.c_str());
        const uint64_t bufsz = r.get_data_bufsz();
        r.set_interrupt(&quit_flag);
        r.lock();
        r.read_header();
        fprintf(stderr, "dada_speed: reader attached (pid %d)\n", getpid());
        while (!quit) {
            void* b = r.open_block();
            if (!b) {
                if (r.was_interrupted()) {
                    res.errors = -1;
                }
                break;
            }
            uint64_t n = r.get_buf_bytes();
            if (n) {
                uint64_t seq = 0;
                memcpy(&seq, b, sizeof(seq));
                if (seq != expect) {
                    if (res.errors < 8)
                        fprintf(stderr,
                                "dada_speed: reader seq error: got %lu want %lu "
                                "(n=%lu blocks=%lu)\n",
                                (unsigned long)seq,
                                (unsigned long)expect,
                                (unsigned long)n,
                                (unsigned long)res.blocks);
                    res.errors++;
                    expect = seq;
                }
                expect++;
                /* the writer also stamps the block number into the last
                   byte; verify it so tail corruption is not silently
                   swallowed into the `sink` checksum */
                unsigned char tail = ((unsigned char*)b)[n - 1];
                if (n == bufsz && tail != (unsigned char)seq) {
                    if (res.errors < 8)
                        fprintf(stderr,
                                "dada_speed: reader tail error: got %02x want %02x "
                                "(blocks=%lu)\n",
                                tail,
                                (unsigned char)seq,
                                (unsigned long)res.blocks);
                    res.errors++;
                }
                sink += tail;
                res.bytes += n;
            }
            r.close_block(n);
            res.blocks++;
        }
        res.done_span = now_s() - t0;
        fprintf(stderr,
                "dada_speed: reader done: %lu blocks %lu bytes, %d seq errors\n",
                (unsigned long)res.blocks,
                (unsigned long)res.bytes,
                res.errors);
        r.close();
        r.unlock();
    } catch (const std::exception& e) {
        fprintf(stderr, "dada_speed: reader: %s\n", e.what());
        res.errors = res.errors ? res.errors : -1;
    }
    if (write(pipe_fd, &res, sizeof(res)) != sizeof(res))
        _exit(1);
    _exit(0);
}

/* ------------------------------------------------------------------
   main
   ------------------------------------------------------------------ */

static void usage()
{
    fprintf(stdout,
            "dada_speed - measure end-to-end ring throughput\n"
            "\n"
            "Usage: dada_speed [options]\n"
            " -b bufsz    size of each data buffer (bytes)  [default: 67108864]\n"
            " -h          show help\n"
            " -k key      hexadecimal shm key               [default: dadc]\n"
            " -n nbufs    number of buffers in ring         [default: 3]\n"
            " -r nread    number of concurrent readers      [default: 1, max 8]\n"
            " -s          skinny mode: stamp head/tail only, no memcpy fill\n"
            " -t secs     writer run time in seconds        [default: 3]\n"
            "\n"
            "Reports fill (writer memcpy) and e2e (slowest reader) GiB/s.\n"
            "Blocks are sequence-verified; seq errors indicate data corruption.\n");
}

static void destroy_rings(key_t key)
{
    jue::IpcBuf d, h;
    if (d.connect(key) == 0)
        d.destroy();
    if (h.connect(key + 1) == 0)
        h.destroy();
}

int main(int argc, char** argv)
{
    key_t key = 0xdadc;
    uint64_t nbufs = 3;
    uint64_t bufsz = 67108864;
    unsigned nreaders = 1;
    double duration = 3.0;
    int verify = 1;
    int arg;

    while ((arg = getopt(argc, argv, "b:hk:n:r:st:")) != -1) {
        switch (arg) {
        case 'b':
            bufsz = strtoull(optarg, nullptr, 0);
            break;
        case 'k':
            key = (key_t)strtoul(optarg, nullptr, 16);
            break;
        case 'n':
            nbufs = strtoull(optarg, nullptr, 0);
            break;
        case 'r':
            nreaders = (unsigned)strtoul(optarg, nullptr, 0);
            break;
        case 's':
            verify = 0;
            break;
        case 't':
            duration = atof(optarg);
            break;
        case 'h':
            usage();
            return 0;
        default:
            usage();
            return 1;
        }
    }

    if (!key) {
        fprintf(stderr, "dada_speed: a non-zero hexadecimal key is required\n");
        return 1;
    }
    if (nreaders < 1 || nreaders > JUESMBUF_READERS) {
        fprintf(stderr,
                "dada_speed: nreaders must be 1..%u\n",
                (unsigned)JUESMBUF_READERS);
        return 1;
    }
    if (bufsz < 4096) {
        fprintf(stderr, "dada_speed: bufsz must be >= 4096\n");
        return 1;
    }
    if (duration <= 0)
        duration = 3.0;

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* create the ring pair: data at key, header ring at key+1 */
    char keystr[16];
    snprintf(keystr, sizeof(keystr), "%x", (unsigned)key);
    g_key = keystr;

    jue::IpcBuf hdr_ring, data_ring;
    try {
        if (hdr_ring.create(key + 1, 4, 4096, nreaders) < 0)
            throw std::runtime_error("cannot create header ring");
        if (data_ring.create(key, nbufs, bufsz, nreaders) < 0)
            throw std::runtime_error("cannot create data ring");
    } catch (const std::exception& e) {
        fprintf(stderr, "dada_speed: %s\n", e.what());
        destroy_rings(key);
        return 1;
    }

    /* Writer opens first (documented attach ordering), then children are
       forked: each reader attaches to a ring that already has an active
       writer. */
    uint64_t src_fill = 0;
    std::vector<char> src;
    double t0 = 0.0;
    int rc = 1;
    std::vector<pid_t> pids;
    std::vector<int> pipefds;

    try {
        jue::DataBlockWrite w(g_key.c_str());
        w.set_interrupt(&quit_flag);
        w.lock();
        w.open();
        char header[64];
        snprintf(header, sizeof(header), "HDR_SIZE      4096\nNBUFS %lu\n",
                 (unsigned long)nbufs);
        w.write_header(header);

        if (verify) {
            src.assign(bufsz, 0);
            for (uint64_t i = 0; i < bufsz; i += 4096)
                src[i] = (char)(i >> 12);
        }

        t0 = now_s();
        for (unsigned ir = 0; ir < nreaders; ++ir) {
            int pfd[2];
            if (pipe(pfd) != 0) {
                fprintf(stderr, "dada_speed: pipe: %s\n", strerror(errno));
                throw std::runtime_error("pipe failed");
            }
            pid_t pid = fork();
            if (pid < 0) {
                fprintf(stderr, "dada_speed: fork: %s\n", strerror(errno));
                throw std::runtime_error("fork failed");
            }
            if (pid == 0) {
                close(pfd[0]);
                /* do not hold read ends of earlier readers' pipes */
                for (int fd : pipefds)
                    close(fd);
                run_reader(pfd[1], t0);   /* never returns */
            }
            close(pfd[1]);
            pids.push_back(pid);
            pipefds.push_back(pfd[0]);
        }

        /* writer loop: fill blocks until the duration elapses */
        uint64_t blocks = 0;
        double t_fill = 0.0;
        double elapsed = 0.0;
        while (elapsed < duration && !quit) {
            void* p = w.open_block();
            if (!p)
                break; /* interrupted */
            if (verify)
                memcpy(p, src.data(), bufsz);
            else
                memset(p, 0xA5, 64);
            *(volatile uint64_t*)p = ++blocks;
            ((volatile unsigned char*)p)[bufsz - 1] = (unsigned char)blocks;
            w.close_block(bufsz);
            elapsed = now_s() - t0;
        }
        t_fill = now_s() - t0;
        w.close(); /* EOD: readers drain the backlog and finish */

        /* collect reader results (children block until EOD, then write) */
        uint64_t total_bytes = blocks * bufsz;
        double worst_span = 0.0;
        int errors = 0;
        for (unsigned ir = 0; ir < nreaders; ++ir) {
            ReaderResult res;
            if (read(pipefds[ir], &res, sizeof(res)) != sizeof(res)) {
                fprintf(stderr, "dada_speed: reader %u died\n", ir);
                errors++;
                continue;
            }
            if (res.errors < 0)
                errors++;
            else
                errors += res.errors;
            if (res.done_span > worst_span)
                worst_span = res.done_span;
        }
        for (pid_t pid : pids) {
            int status;
            waitpid(pid, &status, 0);
        }
        double t_all = now_s() - t0;

        fprintf(stdout,
                "dada_speed: %u reader(s), %lu buf(s) x %lu bytes, run %.1f s\n",
                nreaders, (unsigned long)nbufs, (unsigned long)bufsz, t_all);
        fprintf(stdout,
                "writer: %lu blocks, %.2f GiB in %.3f s  ->  fill %.2f GiB/s\n",
                (unsigned long)blocks,
                double(blocks * bufsz) / 1073741824.0,
                t_fill,
                gibps(blocks * bufsz, t_fill));
        fprintf(stdout,
                "e2e   : %.2f GiB delivered to %u reader(s) in %.3f s  ->  "
                "%.2f GiB/s\n",
                double(total_bytes) / 1073741824.0,
                nreaders,
                worst_span,
                gibps(total_bytes, worst_span));
        if (errors)
            fprintf(stdout, "errors: %d (seq/dead reader)\n", errors);
        rc = errors ? 1 : 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "dada_speed: writer: %s\n", e.what());
        /* readers park until EOD; on writer failure give up on them */
        for (pid_t pid : pids)
            kill(pid, SIGKILL);
        for (pid_t pid : pids) {
            int status;
            waitpid(pid, &status, 0);
        }
    }

    for (int fd : pipefds)
        close(fd);

    /* teardown: destroy the rings (writer dtor already unlocked) */
    try {
        destroy_rings(key);
    } catch (...) {
        fprintf(stderr,
                "dada_speed: ring destroy failed; run dada_cleanup %x\n",
                (unsigned)key);
    }
    return rc;
}
