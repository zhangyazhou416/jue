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
            "Every block is verified against the pattern written by test_write\n"
            "(sequence number in the first 8 bytes, (seq+i) & 0xFF in byte i).\n"
            "The return code is non-zero if any block fails verification.\n"
            "\n"
            "Start test_write first, then this reader: a reader that attaches to a\n"
            "ring no writer has ever opened waits for start-of-data (Ctrl-C works),\n"
            "but starting the writer first guarantees data is already flowing.\n",
            prog,
            prog);
}

/* Verify one block against fill_block()'s pattern.  Returns the number of
   bad bytes; *seq_out receives the in-band sequence number. */
static uint64_t verify_block(const unsigned char* data,
                             uint64_t nbytes,
                             uint64_t block_index,
                             uint64_t* seq_out)
{
    if (nbytes < sizeof(uint64_t))
        return 0; /* nothing to check on a truncated final block */

    uint64_t seq = 0;
    memcpy(&seq, data, sizeof(seq));
    *seq_out = seq;

    uint64_t bad = 0;
    for (uint64_t i = sizeof(seq); i < nbytes; ++i) {
        if (data[i] != (unsigned char) ((seq + i) & 0xFF)) {
            if (bad < 4) {
                fprintf(stderr,
                        "test_read: block %lu (seq %lu): byte %lu: got %02x want %02x\n",
                        (unsigned long) block_index,
                        (unsigned long) seq,
                        (unsigned long) i,
                        data[i],
                        (unsigned char) ((seq + i) & 0xFF));
            }
            bad++;
        }
    }
    return bad;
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

    printf("connected: key=%s blocks=%lu bufsz=%lu bytes\n",
           key.c_str(),
           static_cast<unsigned long>(db->get_data_nbufs()),
           static_cast<unsigned long>(db->get_data_bufsz()));

    // Ctrl-C must stop the reader even while it is parked waiting for the
    // writer to fill buffers: register the signal flag with the block.
    db->set_interrupt(&g_stop);

    // Blocks until a writer has locked the block and produced a header.
    db->lock();
    char* header = db->read_header();
    if (header) {
        printf("--- header ---\n%s\n--------------\n", header);
    } else {
        // Interrupted (Ctrl-C) before the header arrived.
        db->close();
        db->unlock();
        delete db;
        return 0;
    }

    uint64_t block = 0;
    uint64_t total_bytes = 0;
    uint64_t bad_blocks = 0;
    uint64_t bad_bytes = 0;
    uint64_t expect_seq = 0;
    int have_seq = 0; /* first block sets the baseline: mid-stream join */
    double t0 = monotonic_now();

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
        uint64_t bad = verify_block((const unsigned char*) data, nbytes, block, &seq);
        bad_bytes += bad;
        if (bad)
            bad_blocks++;

        if (nbytes >= sizeof(uint64_t)) {
            if (!have_seq) {
                have_seq = 1;
                expect_seq = seq;
            } else if (seq != expect_seq) {
                fprintf(stderr,
                        "test_read: sequence error at block %lu: got %lu want %lu\n",
                        (unsigned long) block,
                        (unsigned long) seq,
                        (unsigned long) expect_seq);
                bad_blocks++;
                expect_seq = seq; /* resynchronise on the block we actually got */
            }
            expect_seq++;
        }

        total_bytes += nbytes;
        block++;

        if (db->close_block(nbytes) < 0) {
            fprintf(stderr, "test_read: close_block failed\n");
            bad_blocks++;
            break;
        }
    }

    double span = monotonic_now() - t0;

    db->close();
    db->unlock();
    delete db;

    if (span <= 0.0)
        span = 1e-9;
    printf("read %lu blocks, %lu bytes in %.3f s (%.2f MiB/s): "
           "%lu bad block(s), %lu bad byte(s)\n",
           (unsigned long) block,
           (unsigned long) total_bytes,
           span,
           (double) total_bytes / (1024.0 * 1024.0) / span,
           (unsigned long) bad_blocks,
           (unsigned long) bad_bytes);

    return bad_blocks ? 1 : 0;
}
