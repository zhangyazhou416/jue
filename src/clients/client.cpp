#include "clients/client.h"
#include <unistd.h>
#include <cstdlib>
#include <stdexcept>

#ifdef HAVE_CUDA
#include <cuda_runtime.h>
#endif

jue::Client::Client(const char* _key)
{
    key_t key;

    // parse key into a dada key
    if (sscanf(_key, "%x", &key) != 1) {
        fprintf(stderr, "bagpipe::DataBlock::DataBlock could not parse %s as psrdada key\n", _key);
        throw std::runtime_error("Bad psrdada key");
    }

    // keys for the header + data unit
    data_block_key = key;
    header_block_key = key + 1;

    ipcbuf_t ipcbuf_init = IPCBUF_INIT;
    ipcio_t ipcio_init = IPCIO_INIT;

    header_block = (ipcbuf_t*)malloc(sizeof(ipcbuf_t));
    *header_block = ipcbuf_init;

    data_block = (ipcio_t*)malloc(sizeof(ipcio_t));
    *data_block = ipcio_init;

    connected = false;
    locked = false;
    block_open = false;
    curr_buf = 0;
    curr_buf_bytes = 0;
    curr_buf_id = 0;
    header = 0;
    header_bufsz = 0;
    header_nbufs = 0;
    header_addresses = NULL;
    data_bufsz = 0;
    data_nbufs = 0;
    data_addresses = NULL;

    device_id = -1;
}