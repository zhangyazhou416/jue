#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "clients/blockread.h"

#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace jue;

static volatile sig_atomic_t g_stop = 0;

static void handle_signal(int /*sig*/) { g_stop = 1; }

static void install_signal_handlers()
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);
}

static double monotonic_now()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

static void usage(const char* prog)
{
    fprintf(stderr,
            "%s - read and verify data blocks from a shared-memory ring buffer\n"
            "\n"
            "usage: %s [key] [seconds]\n"
            "\n"
            "  key       hexadecimal shared-memory key [default: dada (0xdada)]\n"
            "  seconds   read for this many seconds, then stop\n"
            "            [default: 0 = read until end-of-data]\n"
            "\n"
            "Every block is checked against the pattern written by test_write; the\n"
            "return code is non-zero if any block fails verification.\n"
            "\n"
            "Start test_write (let it open the block) before starting this reader:\n"
            "attaching to a block with no active writer sees end-of-data immediately.\n",
            prog,
            prog);
}

/* Validate one block against the pattern produced by test_write. The block
   sequence number is carried in-band in the first 8 bytes, so validation
   works even after the ring has wrapped and the reader joins mid-stream.
   On success the block's sequence number is returned through `seq`. */
static bool check_block(const char* buf, uint64_t size, uint64_t* seq)
{
    uint64_t got = 0;
    if (size < sizeof(got))
        return false;
    memcpy(&got, buf, sizeof(got));
    *seq = got;
    for (uint64_t i = sizeof(got); i < size; ++i) {
        if (buf[i] != static_cast<char>((got + i) & 0xFF))
            return false;
    }
    return true;
}

int main(int argc, char* argv[])
{
    install_signal_handlers();

    std::string key = "dada";
    long seconds = 0;

    if (argc > 3) {
        usage(argv[0]);
        return -1;
    }
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (i == 1)
            key = argv[i];
        else if (i == 2)
            seconds = atol(argv[i]);
    }

    // DataBlockRead also connects inside its constructor, so the explicit
    // connect() below reports "already connected" on stderr. It is kept so
    // the connect step is visible in the test.
    DataBlockRead* db = nullptr;
    try {
        db = new DataBlockRead(key.c_str());
        db->connect();
    } catch (const std::exception& e) {
        fprintf(stderr,
                "test_read: could not connect to key %s: %s\n",
                key.c_str(),
                e.what());
        return -1;
    } catch (const char* msg) {
        fprintf(stderr, "test_read: could not connect to key %s: %s\n", key.c_str(), msg);
        return -1;
    }

    if (db->get_data_bufsz() == 0) {
        fprintf(stderr,
                "test_read: no data block at key 0x%s\n"
                "  create it first with dada_db -k %s\n",
                key.c_str(),
                key.c_str());
        delete db;
        return -1;
    }

    printf("connected: key=0x%s blocks=%lu bufsz=%lu bytes\n",
           key.c_str(),
           static_cast<unsigned long>(db->get_data_nbufs()),
           static_cast<unsigned long>(db->get_data_bufsz()));

    // Blocks until a writer has locked the block and produced a header.
    db->lock();
    char* header = db->read_header();
    printf("--- header ---\n%s\n--------------\n", header);

    uint64_t block = 0;
    uint64_t total_bytes = 0;
    uint64_t bad_blocks = 0;
    uint64_t win_blocks = 0;
    uint64_t win_bytes = 0;
    uint64_t prev_seq = UINT64_MAX; /* not yet seen: no continuity check */
    double t0 = monotonic_now();
    double t_win = t0;

    while (!g_stop) {
        double now = monotonic_now();
        if ((seconds > 0) && (now - t0 >= seconds))
            break;

        void* data = db->open_block();
        if (!data) {
            // No more data available: the writer has raised end-of-data.
            break;
        }

        uint64_t nbytes = db->get_buf_bytes();
        uint64_t seq = 0;
        if (!check_block(static_cast<const char*>(data), nbytes, &seq)) {
            bad_blocks++;
            fprintf(stderr,
                    "test_read: block %lu failed verification\n",
                    static_cast<unsigned long>(block));
        }
        if ((prev_seq != UINT64_MAX) && (seq != prev_seq + 1)) {
            bad_blocks++;
            fprintf(stderr,
                    "test_read: discontinuity at block %lu: got seq %lu after %lu "
                    "(dropped/reordered blocks)\n",
                    static_cast<unsigned long>(block),
                    static_cast<unsigned long>(seq),
                    static_cast<unsigned long>(prev_seq));
        }
        prev_seq = seq;
        if (db->close_block(nbytes) < 0) {
            fprintf(stderr, "test_read: close_block failed\n");
            break;
        }

        block++;
        total_bytes += nbytes;
        win_blocks++;
        win_bytes += nbytes;

        if (now - t_win >= 1.0) {
            printf("  %lu blocks/s, %.2f MB/s   (total %lu blocks, %.2f MB)\n",
                   static_cast<unsigned long>(win_blocks),
                   static_cast<double>(win_bytes) / (1024.0 * 1024.0) / (now - t_win),
                   static_cast<unsigned long>(block),
                   static_cast<double>(total_bytes) / (1024.0 * 1024.0));
            fflush(stdout);
            win_blocks = 0;
            win_bytes = 0;
            t_win = now;
        }
    }

    db->close();
    printf("\ndone: read %lu blocks / %.2f MB in %.2f s, %lu bad\n",
           static_cast<unsigned long>(block),
           static_cast<double>(total_bytes) / (1024.0 * 1024.0),
           monotonic_now() - t0,
           static_cast<unsigned long>(bad_blocks));
    db->unlock();

    delete db;
    return (bad_blocks > 0) ? 1 : 0;
}
