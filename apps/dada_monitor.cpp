#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include "dada_def.h"
#include "smbuf/ipcbuf.hpp"

void usage()
{
    fprintf(stdout,
            "dada_monitor - print the state of the DADA ring buffers every second\n"
            "\n"
            "Usage: dada_monitor [options]\n"
            " -h          show help\n"
            " -k key      hexadecimal shared memory key  [default: %x]\n",
            DADA_DEFAULT_BLOCK_KEY);
}

void signal_handler(int signalValue);
volatile sig_atomic_t quit = 0;

/* one block of counters is 28 columns wide, matching print_block below */
#define MONITOR_COLUMNS "FRE FUL CLR LAG    W    R  "

/* reprint the table header after this many updates */
#define MONITOR_HEADER_EVERY 10

/* print one block of counters: free, full, clear, lag, written, read */
static void print_block(uint64_t nbufs,
                        uint64_t full_bufs,
                        uint64_t clear_bufs,
                        uint64_t lag,
                        uint64_t written,
                        uint64_t read)
{
    /* a disconnected reader slot can report a stale full-counter from a
       previous writer generation; clamp so free cannot underflow */
    uint64_t free_bufs = (full_bufs < nbufs) ? nbufs - full_bufs : 0;
    fprintf(stderr,
            "%3" PRIu64 " %3" PRIu64 " %3" PRIu64 " %3" PRIu64 " %5" PRIu64
            " %5" PRIu64 " ",
            free_bufs,
            full_bufs,
            clear_bufs,
            lag,
            written,
            read);
}

/* print the block titles and the column header line */
static void print_header(unsigned nreader)
{
    fprintf(stderr, "\n%-28s", "HEADER");
    if (nreader == 1)
        fprintf(stderr, "%-28s\n", "DATA");
    else {
        char label[32];
        for (unsigned iread = 0; iread < nreader; iread++) {
            snprintf(label, sizeof(label), "DATA%u", iread);
            fprintf(stderr, "%-28s", label);
        }
        fprintf(stderr, "\n");
    }

    fprintf(stderr, "%-28s", MONITOR_COLUMNS);
    for (unsigned iread = 0; iread < nreader; iread++)
        fprintf(stderr, "%-28s", MONITOR_COLUMNS);
    fprintf(stderr, "\n");
}

int main(int argc, char** argv)
{
    key_t dada_key = DADA_DEFAULT_BLOCK_KEY;

    int arg;
    while ((arg = getopt(argc, argv, "hk:")) != -1) {
        switch (arg) {
        case 'h':
            usage();
            return 0;

        case 'k':
            if (sscanf(optarg, "%x", &dada_key) != 1) {
                fprintf(stderr, "dada_monitor: could not parse key from %s\n", optarg);
                return -1;
            }
            break;

        default:
            usage();
            return -1;
        }
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    /* hexadecimal shared memory key */
    jue::IpcBuf data_block;
    if (data_block.connect(dada_key) < 0) {
        fprintf(stderr,
                "dada_monitor: could not connect to data block with key 0x%x\n",
                dada_key);
        return -1;
    }

    jue::IpcBuf header_block;
    if (header_block.connect(dada_key + 1) < 0) {
        fprintf(stderr,
                "dada_monitor: could not connect to header block with key 0x%x\n",
                dada_key + 1);
        return -1;
    }

    uint64_t hdr_bufsz = header_block.get_bufsz();
    uint64_t hdr_nbufs = header_block.get_nbufs();
    uint64_t hdr_bytes = hdr_nbufs * hdr_bufsz;

    fprintf(stderr, "HEADER BLOCK:\n");
    fprintf(stderr, "Number of buffers: %" PRIu64 "\n", hdr_nbufs);
    fprintf(stderr, "Buffer size: %" PRIu64 "\n", hdr_bufsz);
    fprintf(stderr, "Total buffer memory: %" PRIu64 " KB\n", hdr_bytes / 1024);

    uint64_t data_bufsz = data_block.get_bufsz();
    uint64_t data_nbufs = data_block.get_nbufs();
    uint64_t data_bytes = data_nbufs * data_bufsz;
    unsigned nreader = data_block.get_nreaders();

    fprintf(stderr, "\nDATA BLOCK:\n");
    fprintf(stderr, "Number of readers: %u\n", nreader);
    fprintf(stderr, "Number of buffers: %" PRIu64 "\n", data_nbufs);
    fprintf(stderr, "Buffer size: %" PRIu64 "\n", data_bufsz);
    fprintf(stderr, "Total buffer memory: %" PRIu64 " MB\n", data_bytes / (1024 * 1024));

    print_header(nreader);

    unsigned since_header = 0;
    while (!quit) {
        if (since_header >= MONITOR_HEADER_EVERY) {
            print_header(nreader);
            since_header = 0;
        }
        print_block(hdr_nbufs,
                    header_block.get_nfull(),
                    header_block.get_nclear(),
                    0,
                    header_block.get_write_count(),
                    header_block.get_read_count());

        for (unsigned iread = 0; iread < nreader; iread++)
            print_block(data_nbufs,
                        data_block.get_nfull_iread(iread),
                        data_block.get_nclear_iread(iread),
                        data_block.lag_blocks(iread),
                        data_block.get_write_count(),
                        data_block.get_read_count_iread(iread));

        fprintf(stderr, "\n");

        since_header++;
        sleep(1);
    }

    header_block.disconnect();
    data_block.disconnect();

    return 0;
}

void signal_handler(int signalValue)
{
    quit = 1;
    return;
}
