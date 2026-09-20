/***************************************************************************
 *
 *    dada_header - print the DADA ASCII header of an existing ring buffer.
 *
 *    Attaches as a non-consuming viewer to the header ring (key + 1 of a
 *    DataBlock pair), prints the next available header text to stdout,
 *    and leaves the ring untouched. Useful inside shell pipelines:
 *
 *      dada_header -k dada | grep OBS_NAME
 *
 *    Licensed under the Academic Free License version 2.1
 *
 ****************************************************************************/

#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "smbuf/ipcbuf.hpp"

volatile sig_atomic_t quit = 0;
volatile int quit_flag = 0;

void signal_handler(int /*signal_value*/)
{
    quit = 1;
    quit_flag = 1;
}

void usage()
{
    fprintf(stdout,
            "dada_header - print the ASCII header of a DADA ring buffer\n"
            "\n"
            "Usage: dada_header [options]\n"
            " -h          show help\n"
            " -k key      hexadecimal shared memory key  [default: dada]\n"
            " -a all      keep printing headers (deduplicated) until the writer\n"
            "             closes; headers advance only as the ring's readers\n"
            "             consume them\n");
}

int main(int argc, char** argv)
{
    key_t dada_key = 0x0000dada;
    int all = 0;
    int arg;

    while ((arg = getopt(argc, argv, "hk:a")) != -1) {
        switch (arg) {
        case 'h':
            usage();
            return 0;
        case 'k':
            if (sscanf(optarg, "%x", &dada_key) != 1) {
                fprintf(stderr, "dada_header: could not parse key '%s'\n", optarg);
                return 1;
            }
            break;
        case 'a':
            all = 1;
            break;
        default:
            usage();
            return 1;
        }
    }

    signal(SIGINT, signal_handler);

    /* The header ring of a DataBlock pair lives one key increment above
       the data block (DataBlock uses key+1 for headers). */
    jue::IpcBuf header_block;

    header_block.set_interrupt(&quit_flag);

    if (header_block.connect(dada_key + 1) < 0) {
        fprintf(stderr,
                "dada_header: could not connect to header block at key %x\n",
                static_cast<unsigned>(dada_key + 1));
        return 1;
    }

    /* The viewer does not consume: get_next_readable recomputes its
       position from the real readers' counters every call, so until a
       reader consumes the ring it keeps returning the same buffer.  Track
       what we have already shown to avoid printing duplicates, and sleep
       briefly between repeats so -a does not busy-spin. */
    uint64_t last_viewbuf = ~(uint64_t)0;
    int printed = 0;
    while (!quit) {
        uint64_t bytes = 0;
        char* header = header_block.get_next_readable(&bytes, (char*)&quit_flag);
        if (!header) {
            if (header_block.was_interrupted())
                fprintf(stderr, "dada_header: interrupted\n");
            else if (!header_block.eod())
                fprintf(stderr, "dada_header: no header available\n");
            break;
        }

        uint64_t viewbuf = header_block.get_viewbuf();
        if (viewbuf != last_viewbuf) {
            /* Header text is NUL terminated inside the buffer; bound the
               scan to the announced byte count in case a writer misbehaved. */
            uint64_t len = strnlen(header, bytes);
            fwrite(header, 1, len, stdout);
            fprintf(stdout, "\n");
            printed++;
            last_viewbuf = viewbuf;
        } else {
            usleep(100000); /* no new header yet */
        }

        if (!all)
            break;

        /* -a mode: stop once the writer is no longer active.  Without
           this a viewer lingers forever on an idle ring after the writer
           closed (or before one ever attached).  A writer mid-transition
           (WCHANGE between two transfers) still counts as active. */
        int w_state = header_block.get_sync_ptr()->w_state;
        if (w_state != static_cast<int>(jue::State::WRITING) &&
            w_state != static_cast<int>(jue::State::WCHANGE)) {
            fprintf(stderr, "dada_header: writer no longer active\n");
            break;
        }
    }

    header_block.disconnect();
    return printed ? 0 : 1;
}
