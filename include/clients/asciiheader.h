#ifndef __AsciiHeader_h
#define __AsciiHeader_h

#include <stdint.h>

#include <string>

#define DEFAULT_HEADER_SIZE 4096

namespace jue {

/*! DADA-style ASCII keyword/value header.
 *
 *  Backed by a std::string: every mutation is bounded and reallocation is
 *  automatic, so long values can no longer overflow a fixed buffer.
 *  Not thread-safe for concurrent mutation — one instance per thread.
 */
class AsciiHeader
{
public:
    AsciiHeader();

    explicit AsciiHeader(uint32_t header_size);

    AsciiHeader(const AsciiHeader& obj);

    ~AsciiHeader() = default;

    void clone(const AsciiHeader& obj);

    /*! NUL-terminated header text (stable until the next mutation) */
    const char* raw() const { return header_.c_str(); }

    /*! Grow the capacity hint to at least new_size bytes */
    void resize(uint32_t new_size);

    /*! Configured capacity hint in bytes */
    uint32_t get_header_size() const;

    /*! Length of the header text, excluding the terminator */
    uint32_t get_header_length() const;

    void reset() { header_.clear(); }

    void load_from_file(const char* filename);

    void load_from_str(const char* header_str);

    void append_from_str(const char* header_str);

    /*! Read a value: vsscanf-style format, returns the number of items
     *  assigned, or -1 when the keyword is absent */
    int get(const char* keyword, const char* format, ...) const;

    int set(const char* keyword, const char* code, ...);

    int del(const char* keyword);

    static int header_get(const char* hdr, const char* keyword, const char* format, ...);

    static char* header_find(const char* hdr, const char* keyword);

    static uint64_t get_size_fd(int fd);

    static long fileread(const char* filename, char* buffer, unsigned bufsz);

    static long filesize(const char* filename);

    static long header_read(const char* filename, char* buffer, unsigned bufsz);

    static const char* whitespace;

private:
    std::string header_;

    /* Configured capacity hint (rounds up to DEFAULT_HEADER_SIZE) */
    uint32_t header_size_;

    /* Byte offset of the line holding `keyword`, or npos */
    size_t find(const char* keyword) const;
};

} // namespace jue

#endif
