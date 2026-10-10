#include "clients/blockview.h"
#include <cstring>
#include <stdexcept>

namespace jue {

DataBlockView::DataBlockView(const char* key) : DataBlock(key) { connect(); }

DataBlockView::~DataBlockView()
{
    /* Destructors must never propagate exceptions */
    try {
        if (locked)
            unlock();
        if (connected)
            disconnect();
    } catch (const std::exception& e) {
        fprintf(stderr, "jue::DataBlockView::~DataBlockView(): %s\n", e.what());
    }
}

void DataBlockView::lock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockView::lock() not connected to data block");

    if (locked)
        throw std::runtime_error("jue::DataBlockView::lock() block already locked");

    // a viewer opens the data block as an inactive reader ('r')
    if (data_block->open('r') < 0)
        throw std::runtime_error(
            "jue::DataBlockView::lock() could not open data block for viewing");

    locked = true;
}

void DataBlockView::unlock()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockView::unlock() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockView::unlock() data block was not locked");

    // a viewer does not close the data block
    locked = false;
}

void DataBlockView::close()
{
    if (!connected)
        throw std::runtime_error("jue::DataBlockView::close() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockView::close() not locked as viewer");

    // a viewer has no close semantics; there is nothing to finalise
}

void DataBlockView::read_header()
{
    header_size = 0;

    char* header_ptr = header_block->get_next_read(&header_size);
    if (!header_ptr) {
        if (header_block->was_interrupted()) {
            /* Interrupted (e.g. Ctrl-C) while parked waiting for the
               header: not an error, let the caller exit cleanly. */
            fprintf(stderr, "jue::DataBlockView::read_header() interrupted\n");
            return;
        }
        throw std::runtime_error(
            "jue::DataBlockView::read_header() could not get next header buffer");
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
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockView::open_block() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockView::open_block() not locked as viewer");

    curr_buf = (void*)data_block->open_block_read(&curr_buf_bytes, &curr_buf_id);
    return curr_buf;
}

bool DataBlockView::get_block_meta(uint64_t* seq, uint64_t* user0, uint64_t* user1, uint32_t* out_flags) const
{
    const ipcbufmeta_t* m = data_block->get_block_meta();
    if (!m)
        return false;
    if (seq)
        *seq = m->seq;
    if (user0)
        *user0 = m->user[0];
    if (user1)
        *user1 = m->user[1];
    if (out_flags)
        *out_flags = m->flags;
    return true;
}

uint64_t DataBlockView::lag_blocks() const
{
    /* The viewer follows the most-behind reader (min r_buf), so its lag
       is the max over all configured reader slots. */
    uint64_t lag = 0;
    for (unsigned i = 0; i < data_block->get_nreaders(); ++i) {
        uint64_t l = data_block->lag_blocks(static_cast<int>(i));
        if (l > lag)
            lag = l;
    }
    return lag;
}

ssize_t DataBlockView::close_block(uint64_t bytes)
{
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockView::close_block() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockView::close_block() not locked as viewer");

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
    if (!connected)
        throw std::runtime_error(
            "jue::DataBlockView::get_curr_buf() not connected to data block");

    if (!locked)
        throw std::runtime_error("jue::DataBlockView::get_curr_buf() not locked as viewer");

    return curr_buf;
}

int64_t DataBlockView::read(void* ptr, uint64_t bytes)
{
    int64_t bytes_read = data_block->read((char*)ptr, bytes);
    if (bytes_read < 0)
        throw std::runtime_error("jue::DataBlockView::read() ipcio_read error");

    return bytes_read;
}

size_t DataBlockView::seek(int64_t offset, int whence)
{
    return (size_t)data_block->seek(offset, whence);
}

} // namespace jue
