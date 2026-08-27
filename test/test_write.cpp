#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "clients/blockwrite.h"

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
            "%s - stream data blocks into a shared-memory ring buffer\n"
            "\n"
            "usage: %s [key] [seconds]\n"
            "\n"
            "  key       hexadecimal shared-memory key [default: dada (0xdada)]\n"
            "  seconds   write for this many seconds, then raise end-of-data\n"
            "            [default: 0 = write until Ctrl-C]\n"
            "\n"
            "Prerequisites:\n"
            "  - create the ring buffer first:  dada_db -k <key> -n <nbufs> -b <bufsz>\n"
            "  - start this writer, then start test_read with the same key.\n"
            "    (A reader that attaches before the writer opens the block sees\n"
            "    end-of-data immediately - an ipcbuf limitation, not a test bug.)\n"
            "  - the writer blocks once the ring is full until the reader drains it\n",
            prog,
            prog);
}

static void set_utc_start(char* buf, size_t len)
{
    time_t now;
    struct tm tm_utc;
    time(&now);
    gmtime_r(&now, &tm_utc);
    snprintf(buf,
             len,
             "%04d-%02d-%02d-%02d:%02d:%02d",
             tm_utc.tm_year + 1900,
             tm_utc.tm_mon + 1,
             tm_utc.tm_mday,
             tm_utc.tm_hour,
             tm_utc.tm_min,
             tm_utc.tm_sec);
}

/* Deterministic per-block pattern so the reader can verify every byte.
   The block sequence number is carried in-band in the first 8 bytes and the
   remainder is filled with a pattern derived from it. Carrying the number in
   the data means validation still works once the ring has wrapped and the
   reader joins mid-stream. */
static void fill_block(char* buf, uint64_t size, uint64_t block)
{
    memcpy(buf, &block, sizeof(block));
    for (uint64_t i = sizeof(block); i < size; ++i) {
        buf[i] = static_cast<char>((block + i) & 0xFF);
    }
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

    // DataBlockWrite also connects inside its constructor, so the explicit
    // connect() below reports "already connected" on stderr. It is kept so
    // the connect step is visible in the test.
    DataBlockWrite* db = nullptr;
    try {
        db = new DataBlockWrite(key.c_str());
        db->connect();
    } catch (const std::exception& e) {
        fprintf(stderr,
                "test_write: could not connect to key %s: %s\n",
                key.c_str(),
                e.what());
        return -1;
    } catch (const char* msg) {
        fprintf(
            stderr, "test_write: could not connect to key %s: %s\n", key.c_str(), msg);
        return -1;
    }

    // Ctrl-C must stop the writer even while it is parked waiting for a
    // reader to clear buffers: register the signal flag with the block.
    db->set_interrupt(&g_stop);

    uint64_t buf_size = db->get_data_bufsz();
    if (buf_size == 0) {
        fprintf(stderr,
                "test_write: no data block at key 0x%s\n"
                "  create it first with dada_db -k %s\n",
                key.c_str(),
                key.c_str());
        delete db;
        return -1;
    }

    printf("connected: key=0x%s blocks=%lu bufsz=%lu bytes\n",
           key.c_str(),
           static_cast<unsigned long>(db->get_data_nbufs()),
           static_cast<unsigned long>(buf_size));

    char* buf = new char[buf_size];

    db->lock();
    db->open();

    // Build the ASCII header in memory; no external config file is needed.
    AsciiHeader ascii_header(static_cast<uint32_t>(db->get_header_bufsz()));
    char time_buf[64];
    set_utc_start(time_buf, sizeof(time_buf));
    ascii_header.set(
        "HDR_SIZE", "%lu", static_cast<unsigned long>(ascii_header.get_header_size()));
    ascii_header.set("UTC_START", "%s", time_buf);
    ascii_header.set("OBS_NAME", "%s", "jue-demo");
    db->write_header(ascii_header.raw());

    printf("UTC_START = %s\n", time_buf);
    printf(
        "writing %lu-byte blocks (Ctrl-C to stop; start test_read in another terminal)\n",
        static_cast<unsigned long>(buf_size));

    uint64_t block = 0;
    uint64_t total_bytes = 0;
    uint64_t win_blocks = 0;
    uint64_t win_bytes = 0;
    double t0 = monotonic_now();
    double t_win = t0;
    uint64_t i = 0;
    while (!g_stop) {
        double now = monotonic_now();
        if ((seconds > 0) && (now - t0 >= seconds))
            break;

        // fill_block(buf, buf_size, block);
        // ssize_t nwritten = db->write_data(buf, buf_size);
        // if (nwritten != static_cast<ssize_t>(buf_size)) {
        //     fprintf(stderr,
        //             "test_write: short write: %zd of %lu bytes\n",
        //             nwritten,
        //             static_cast<unsigned long>(buf_size));
        //     break;
        // }

        void* data = db->open_block();
        if (!data) {
            // No more data available: the writer has raised end-of-data.
            break;
        }

        fill_block((char*)data, buf_size, block);

        // if (i == 4) {
        //     /* Force stop: closing a block with fewer bytes than bufsz ends
        //        the transfer — mark_filled raises end-of-data on this xfer,
        //        so the reader sees this short block as the last one. */
        //     if (db->close_block(1) < 0) {
        //         fprintf(stderr, "test_write: close_block failed\n");
        //         break;
        //     }
        //     printf("%ld\n", i++);
        //     break;
        // }

        if (db->close_block(buf_size) < 0) {
            fprintf(stderr, "test_write: close_block failed\n");
            break;
        }

        printf("%ld\n", i++);
    }

    // Raising end-of-data lets a running reader finish cleanly.
    db->close();
    db->unlock();

    delete[] buf;
    delete db;
    return 0;
}
