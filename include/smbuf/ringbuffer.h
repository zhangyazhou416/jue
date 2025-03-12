#ifndef __BUFFER_H
#define __BUFFER_H

#include <stdint.h>
#include <stdlib.h>

namespace jue {

class RingBuffer {

public:
    RingBuffer();

    ~RingBuffer();

private:
    /* the reader's number */
    uint8_t nreader;

    /* the shared memory buffer's number */
    uint64_t nbuf;

    /* the shared memory buffer's size (byte) */
    uint64_t bufsize;

    /* the shared memory buffer's key */
    key_t key;
};

}

#endif