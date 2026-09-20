/***************************************************************************
 *
 *    Copyright (C) 2010-2026 by Andrew Jameson and Willem van Straten
 *    Licensed under the Academic Free License version 2.1
 *
 ****************************************************************************/

#include <getopt.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <sys/ipc.h>
#include <sys/shm.h>

#include "dada_def.h"
#include "smbuf/ipcbuf.hpp"
#include "smbuf/ipcutil.h"

#ifdef HAVE_HWLOC
#include <hwloc.h>
#endif

/* ------------------------------------------------------------------ *
 *  Huge-page constants (from Linux kernel headers).                  *
 *  Defined locally so we don't depend on <asm-generic/hugetlb_encode.h>. *
 * ------------------------------------------------------------------ */

#ifndef SHM_HUGETLB
#define SHM_HUGETLB 04000
#endif

#ifndef HUGETLB_FLAG_ENCODE_SHIFT
#define HUGETLB_FLAG_ENCODE_SHIFT 26
#endif

/* ******************************************************************** */

void usage()
{
    fprintf(stdout,
            "dada_db - create or destroy the DADA shared memory ring buffer\n"
            "\n"
            "Usage: dada_db [options]\n"
            " -a hdrsz    size of each header buffer (in bytes) [default: %" PRIu64 "]\n"
            " -b bufsz    size of each buffer (in bytes) [default: %" PRIu64 "]\n"
#ifdef HAVE_HWLOC
            " -c node     assign memory from NUMA node  [default: all nodes]\n"
#endif
            " -d          destroy the shared memory area [default: create]\n"
#ifdef HAVE_CUDA
            " -g id       allocate data buffers on GPU with device id\n"
#endif
            " -h          show help\n"
            " -k key      hexadecimal shared memory key  [default: %x]\n"
            " -l          lock the shared memory in RAM\n"
            " -n nbufs    number of buffers in ring      [default: %" PRIu64 "]\n"
            " -p          page all blocks into RAM\n"
            " -r nread    number of readers              [default: 1]\n"
#ifdef SHM_HUGETLB
            " -u          use huge pages for data buffers\n"
#endif
            " -w          persistence mode, wait for signal before destroying db\n"
#ifdef HUGETLB_FLAG_ENCODE_SHIFT
            " -z pagesz   if huge pages for the data buffers are enabled (-u), sets "
            "the size of the huge pages in bytes.  Valid values depend on the host "
            "architecture and system configuration. If unspecified, the default "
            "system huge page size will be used.\n"
#endif
            ,
            DADA_DEFAULT_HEADER_SIZE,
            DADA_DEFAULT_BLOCK_SIZE,
            DADA_DEFAULT_BLOCK_KEY,
            DADA_DEFAULT_BLOCK_NUM);
}

void signal_handler(int signalValue);
char quit = 0;

int main(int argc, char** argv)
{
    uint64_t nbufs = DADA_DEFAULT_BLOCK_NUM;
    uint64_t bufsz = DADA_DEFAULT_BLOCK_SIZE;

    uint64_t nhdrs = JUESMBUF_XFERS;
    uint64_t hdrsz = DADA_DEFAULT_HEADER_SIZE;

    key_t dada_key = DADA_DEFAULT_BLOCK_KEY;

    jue::IpcBuf data_block;
    jue::IpcBuf header;

    int page = 0;
    int hugepages = 0;
    size_t hugepage_sz = 0;
    size_t hugepage_sz_log2 = 0;

    int destroy = 0;
    int lock = 0;
    int persist = 0;
    int arg;
    unsigned num_readers = 1;

    int device_id = -1;

#ifdef HAVE_HWLOC
    hwloc_topology_t topology;

    // Allocate and initialize topology object.
    hwloc_topology_init(&topology);

    // Perform the topology detection.
    hwloc_topology_load(topology);

    // numa node to bind to
    int numa_node = -1;
#endif

    const char* getopt_str = "a:b:dhk:ln:pr:w"
#ifdef HAVE_CUDA
                             "g:"
#endif
#ifdef HAVE_HWLOC
                             "c:"
#endif
#ifdef SHM_HUGETLB
                             "u"
#endif
#ifdef HUGETLB_FLAG_ENCODE_SHIFT
                             "z:"
#endif
        ;

    while ((arg = getopt(argc, argv, getopt_str)) != -1) {
        switch (arg) {
        case 'h':
            usage();
            return 0;

        case 'a':
            if (sscanf(optarg, "%" PRIu64 "", &hdrsz) != 1) {
                fprintf(stderr, "dada_db: could not parse hdrsz from %s\n", optarg);
                return -1;
            }
            break;

        case 'b':
            if (sscanf(optarg, "%" PRIu64 "", &bufsz) != 1) {
                fprintf(stderr, "dada_db: could not parse bufsz from %s\n", optarg);
                return -1;
            }
            break;

#ifdef HAVE_HWLOC
        case 'c':
            if (sscanf(optarg, "%d", &numa_node) != 1) {
                fprintf(stderr, "dada_db: could not parse numa_node from %s\n", optarg);
                return -1;
            }

            int numa_nodes = hwloc_get_nbobjs_by_type(topology, HWLOC_OBJ_NODE);
            if ((numa_node < 0) || (numa_node >= numa_nodes)) {
                fprintf(stderr,
                        "dada_db: only %d NUMA nodes available on this machine\n",
                        numa_nodes);
                return -1;
            }
            break;
#endif

        case 'd':
            destroy = 1;
            break;

#ifdef HAVE_CUDA
        case 'g':
            if (sscanf(optarg, "%d", &device_id) != 1) {
                fprintf(stderr, "dada_db: could not parse device ID from %s\n", optarg);
                return -1;
            }
            break;
#endif

        case 'k':
            if (sscanf(optarg, "%x", &dada_key) != 1) {
                fprintf(stderr, "dada_db: could not parse key from %s\n", optarg);
                return -1;
            }
            break;

        case 'n':
            if (sscanf(optarg, "%" PRIu64 "", &nbufs) != 1) {
                fprintf(stderr, "dada_db: could not parse nbufs from %s\n", optarg);
                return -1;
            }
            break;

        case 'r':
            if (sscanf(optarg, "%d", &num_readers) != 1) {
                fprintf(stderr,
                        "dada_db: could not parse number of readers from %s\n",
                        optarg);
                return -1;
            }
            break;

#ifdef SHM_HUGETLB
        case 'u':
            hugepages = 1;
            break;
#endif

        case 'l':
            lock = 1;
            break;

        case 'p':
            page = 1;
            break;

        case 'w':
            persist = 1;
            break;

#ifdef HUGETLB_FLAG_ENCODE_SHIFT
        case 'z':
            if (sscanf(optarg, "%" PRIu64, &hugepage_sz) != 1) {
                fprintf(
                    stderr, "dada_db: could not parse huge page size from %s\n", optarg);
                return -1;
            }
            break;
#endif
        default:
            fprintf(stderr, "dada_db: unknown option '%c' (or missing argument)\n", arg);
            usage();
            return -1;
        }
    }

#ifdef HAVE_CUDA
    if (device_id >= 0 && !persist) {
        fprintf(stderr, "ERROR: use of GPU memory mandates persistence mode\n");
        return -1;
    }
#endif

#ifdef HUGETLB_FLAG_ENCODE_SHIFT
    if (hugepage_sz > 0 && hugepage_sz < 4096) {
        fprintf(stderr,
                "ERROR: huge page size [%" PRIu64 "] must be at least 4096 bytes\n",
                hugepage_sz);
        return -1;
    }
    if (hugepage_sz >= 4096) {
        if ((hugepage_sz & (hugepage_sz - 1)) !=
            0) // Check that hugepage_sz is a power of 2
        {
            fprintf(stderr,
                    "ERROR: huge page size [%" PRIu64 "] must be a power of 2\n",
                    hugepage_sz);
            return -1;
        }

        // ffsll returns the index of the first non-zero bit (1-indexed), which is
        // equivalent to log2(x) + 1 if x is a power of 2
        hugepage_sz_log2 = ffsll(hugepage_sz) - 1;
    }
#endif

    if (nbufs < 1 || nbufs > 54) {
        fprintf(stderr,
                "ERROR: nbufs [%" PRIu64 "] must be in [1, 54] -- the upper bound keeps"
                " every buffer segment inside the default dada_cleanup scan depth"
                " (JUE_CLEANUP_DEFAULT_INCREMENTS)\n",
                nbufs);
        return -1;
    }

    if (bufsz < 1) {
        fprintf(stderr, "ERROR: bufsz must be at least 1 byte\n");
        return -1;
    }

    if (hdrsz < DADA_DEFAULT_HEADER_SIZE) {
        fprintf(stderr,
                "ERROR: header size must be greater than the default header size "
                "[%" PRIu64 "]\n",
                DADA_DEFAULT_HEADER_SIZE);
        return -1;
    }

    if (num_readers < 1 || num_readers > JUESMBUF_READERS) {
        fprintf(stderr,
                "Number of readers was not sensible: %u (max %d)\n",
                num_readers,
                JUESMBUF_READERS);
        return -1;
    }

    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    signal(SIGHUP, signal_handler);

    // data block creation
    if (!destroy) {
        // binding to a numa node
#ifdef HAVE_HWLOC
        if (numa_node >= 0) {
            hwloc_obj_t obj = hwloc_get_obj_by_type(topology, HWLOC_OBJ_NODE, numa_node);
            if (obj) {
                hwloc_membind_policy_t policy = HWLOC_MEMBIND_BIND;
                hwloc_membind_flags_t flags =
                    HWLOC_MEMBIND_MIGRATE | HWLOC_MEMBIND_STRICT;

                int result =
                    hwloc_set_membind_nodeset(topology, obj->nodeset, policy, flags);
                if (result < 0) {
                    fprintf(stderr,
                            "dada_db: failed to set memory binding policy: %s\n",
                            strerror(errno));
                    return -1;
                }
            } else
                fprintf(stderr,
                        "dada_db: failed to get_obj_by_type for numa_node=%d\n",
                        numa_node);
        }
#endif

        // Build shared memory flags (huge page support)
        int data_create_flag = 0;
#ifdef SHM_HUGETLB
        if (hugepages) {
            data_create_flag |= SHM_HUGETLB;
#ifdef HUGETLB_FLAG_ENCODE_SHIFT
            if (hugepage_sz_log2 != 0) {
                data_create_flag |= (hugepage_sz_log2 << HUGETLB_FLAG_ENCODE_SHIFT);
            }
#endif
        }
#endif

        // create data ring buffer
        if (data_block.create(
                dada_key, nbufs, bufsz, num_readers, device_id, data_create_flag) < 0) {
            fprintf(stderr, "Could not create DADA data block\n");
            return -1;
        }
        fprintf(stderr,
                "Created DADA data block with"
                " nbufs=%" PRIu64 " bufsz=%" PRIu64 " nread=%d\n",
                nbufs,
                bufsz,
                num_readers);

        // create header ring buffer
        if (header.create(dada_key + 1, nhdrs, hdrsz, num_readers) < 0) {
            fprintf(stderr, "Could not create DADA header block\n");
            data_block.destroy(); /* do not orphan the data ring */
            return -1;
        }
        fprintf(stderr,
                "Created DADA header block with nhdrs = %" PRIu64 ", hdrsz "
                "= %" PRIu64 " bytes, nread=%d\n",
                nhdrs,
                hdrsz,
                num_readers);

        // locking of memory buffers
        if (lock) {
            if (data_block.lock_buffers() < 0) {
                fprintf(stderr, "Could not lock DADA data block into RAM\n");
                data_block.destroy();
                header.destroy();
                return -1;
            }
            if (header.lock_buffers() < 0) {
                fprintf(stderr, "Could not lock DADA header block into RAM\n");
                data_block.destroy();
                header.destroy();
                return -1;
            }
        }

        // paging of memory buffers
        if (page) {
            if (header.page_buffers() < 0) {
                fprintf(stderr, "Could not page DADA header block into RAM\n");
                data_block.destroy();
                header.destroy();
                return -1;
            }

            if (data_block.page_buffers() < 0) {
                fprintf(stderr, "Could not page DADA data block into RAM\n");
                data_block.destroy();
                header.destroy();
                return -1;
            }
        }

        // persistence of application
        if (persist) {
            while (!quit) {
                usleep(100000);
            }
        }
    }

#ifdef HAVE_HWLOC
    // Destroy topology object.
    hwloc_topology_destroy(topology);
#endif

    // if the data block is to be destroyed at the end of this program
    if (destroy || persist) {
        if (!persist) {
            // Pre-check: see if the shared memory actually exists
            if (shmget(dada_key, 0, 0) < 0) {
                fprintf(
                    stderr, "dada_db: no shared memory found with key 0x%x\n", dada_key);
                return 1;
            }
            if (data_block.connect(dada_key) < 0) {
                fprintf(stderr, "dada_db: could not connect to DADA data block\n");
                return 1;
            }
        }
        data_block.destroy();

        if (!persist) {
            if (shmget(dada_key + 1, 0, 0) < 0) {
                fprintf(stderr,
                        "dada_db: no header block found with key 0x%x\n",
                        dada_key + 1);
                return 1;
            }
            if (header.connect(dada_key + 1) < 0) {
                fprintf(stderr, "dada_db: could not connect to DADA header block\n");
                return 1;
            }
        }
        header.destroy();

        fprintf(stderr, "Destroyed DADA data and header blocks\n");

        return 0;
    }

    return 0;
}

void signal_handler(int signalValue)
{
    quit = 1;
    return;
}
