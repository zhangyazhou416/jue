/***************************************************************************
 *
 *    dada_cleanup - remove orphaned System V IPC objects left behind by a
 *    crashed dada_db / blockwrite / blockread / dada_monitor process.
 *
 *    A killed pipeline leaves its shared-memory segments and semaphore
 *    sets resident; subsequent IpcBuf::create() calls on the same key
 *    fail with EEXIST until they are removed. This tool walks the key
 *    layout produced by IpcBuf::create() (sync segment at `key`, all
 *    auxiliary objects at key + i*JUE_KEY_INCREMENT) and marks every
 *    object it finds for removal.
 *
 *    Only use on keys whose ring is genuinely dead: IPC objects still
 *    in use by live processes are removed from under them.
 *
 *    Licensed under the Academic Free License version 2.1
 *
 ****************************************************************************/

#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "smbuf/ipcutil.h"

void usage()
{
    fprintf(stdout,
            "dada_cleanup - remove orphaned System V IPC objects for a key\n"
            "\n"
            "Usage: dada_cleanup [options] <key>\n"
            " key         hexadecimal shared memory key (e.g. dada)\n"
            " -h          show help\n"
            " -n ninc     number of key increments to scan [default: %d]\n",
            JUE_CLEANUP_DEFAULT_INCREMENTS);
}

int main(int argc, char** argv)
{
    int arg;
    int max_increments = JUE_CLEANUP_DEFAULT_INCREMENTS;
    key_t key = 0;

    while ((arg = getopt(argc, argv, "hn:")) != -1) {
        switch (arg) {
        case 'h':
            usage();
            return 0;
        case 'n':
            if (sscanf(optarg, "%d", &max_increments) != 1 || max_increments < 1) {
                fprintf(stderr, "dada_cleanup: invalid increment count '%s'\n", optarg);
                return 1;
            }
            break;
        default:
            usage();
            return 1;
        }
    }

    if (optind < argc) {
        key = static_cast<key_t>(strtoul(argv[optind], nullptr, 16));
    }
    if (!key) {
        fprintf(stderr, "dada_cleanup: a non-zero hexadecimal key is required\n");
        usage();
        return 1;
    }

    int removed = ipc_cleanup(key, max_increments);
    unsigned hdr_key = static_cast<unsigned>(key) + 1u;
    /* A DataBlock pair places the header ring at key+1 — a plain +1 that no
       key-increment scan of the data ring reaches.  Skip it when the +1
       wraps past 32 bits (key 0xffffffff): key 0 is IPC_PRIVATE, never a
       real ring. */
    if (hdr_key != 0)
        removed += ipc_cleanup(static_cast<key_t>(hdr_key), max_increments);
    fprintf(stdout,
            "dada_cleanup: removed %d IPC object(s) for key %x and %x (+%d increments)\n",
            removed,
            static_cast<unsigned>(key),
            hdr_key,
        max_increments);

    return 0;
}
