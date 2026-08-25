#include "clients/blockview.h"
#include <cstring>

namespace jue {

DataBlockView::DataBlockView(const char* key) : DataBlock(key) { connect(); }

DataBlockView::~DataBlockView()
{
    if (locked)
        unlock();
    if (connected)
        disconnect();
}

void DataBlockView::lock()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::lock() not connected to data block\n");
        exit(-1);
    }

    if (locked) {
        fprintf(stderr, "jue::DataBlockView::lock() block already locked\n");
        exit(-1);
    }

    // a viewer opens the data block as an inactive reader ('r')
    if (data_block->open('r') < 0) {
        fprintf(stderr,
                "jue::DataBlockView::lock() could not open data block for viewing\n");
        exit(-1);
    }

    locked = true;
}

void DataBlockView::unlock()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::unlock() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockView::unlock() data block was not locked\n");
        exit(-1);
    }

    // a viewer does not close the data block
    locked = false;
}

void DataBlockView::close()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::close() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockView::close() not locked as viewer\n");
        exit(-1);
    }

    // a viewer has no close semantics; there is nothing to finalise
}

void DataBlockView::read_header()
{
    header_size = 0;

    char* header_ptr = header_block->get_next_read(&header_size);
    if (!header_ptr) {
        fprintf(stderr,
                "jue::DataBlockView::read_header() could not get next header buffer\n");
        exit(-1);
    }

    // a viewer does not mark the header buffer as cleared

    size_t to_copy = header_size;
    if (to_copy > header_bufsz - 1)
        to_copy = header_bufsz - 1;

    memcpy(header, header_ptr, to_copy);
    header_size = to_copy;
    ((char*)header)[to_copy] = '\0';
}

void* DataBlockView::open_block()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::open_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockView::open_block() not locked as viewer\n");
        exit(-1);
    }

    curr_buf = (void*)data_block->open_block_read(&curr_buf_bytes, &curr_buf_id);
    return curr_buf;
}

ssize_t DataBlockView::close_block(uint64_t bytes)
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::close_block() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockView::close_block() not locked as viewer\n");
        exit(-1);
    }

    // a viewer does not consume or recycle ring buffer blocks
    curr_buf = 0;
    curr_buf_bytes = 0;
    return 0;
}

int DataBlockView::eod() { return data_block->eod() ? 1 : 0; }

int DataBlockView::view_eod(uint64_t byte_resolution)
{
    IpcIO* db = data_block.get();

    db->set_viewbuf(db->get_viewbuf() + 1);
    if (db->get_write_count() > db->get_viewbuf())
        db->set_viewbuf(db->get_write_count() + 1);

    uint64_t current = db->tell();
    uint64_t too_far = current % byte_resolution;
    if (too_far) {
        int64_t absolute_bytes =
            db->seek(current + byte_resolution - too_far, SEEK_SET);
        if (absolute_bytes < 0)
            return -1;
    }
    return 0;
}

void* DataBlockView::get_curr_buf()
{
    if (!connected) {
        fprintf(stderr, "jue::DataBlockView::get_curr_buf() not connected to data block\n");
        exit(-1);
    }

    if (!locked) {
        fprintf(stderr, "jue::DataBlockView::get_curr_buf() not locked as viewer\n");
        exit(-1);
    }

    return curr_buf;
}

int64_t DataBlockView::read(void* ptr, uint64_t bytes)
{
    int64_t bytes_read = data_block->read((char*)ptr, bytes);
    if (bytes_read < 0) {
        fprintf(stderr, "jue::DataBlockView::read() ipcio_read error\n");
        exit(-1);
    }

    return bytes_read;
}

size_t DataBlockView::seek(int64_t offset, int whence)
{
    return (size_t)data_block->seek(offset, whence);
}

} // namespace jue
