#include "clients/asciiheader.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <stdexcept>
#include <vector>

const char* jue::AsciiHeader::whitespace = " \t\n";

jue::AsciiHeader::AsciiHeader() : header_size_(DEFAULT_HEADER_SIZE) {}

jue::AsciiHeader::AsciiHeader(uint32_t nbytes) : header_size_(nbytes) {}

jue::AsciiHeader::AsciiHeader(const AsciiHeader& obj)
    : header_(obj.header_), header_size_(obj.header_size_)
{
}

void jue::AsciiHeader::clone(const AsciiHeader& obj)
{
    header_ = obj.header_;
    header_size_ = obj.header_size_;
}

void jue::AsciiHeader::resize(uint32_t new_size)
{
    if (new_size > header_size_) {
        header_size_ = new_size;
    }
}

uint32_t jue::AsciiHeader::get_header_size() const { return header_size_; }

uint32_t jue::AsciiHeader::get_header_length() const
{
    return static_cast<uint32_t>(header_.length());
}

void jue::AsciiHeader::load_from_file(const char* filename)
{
    long fsize = filesize(filename);
    if (fsize < 0) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file() stat(%s)\n", filename);
        throw std::runtime_error("could not stat header file");
    }

    std::vector<char> buf(static_cast<size_t>(fsize) + 1);
    if (fileread(filename, buf.data(), static_cast<unsigned>(fsize) + 1) < 0) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file()::fileread\n");
        throw std::runtime_error("could not read header from file");
    }

    /* The declared HDR_SIZE bounds the meaningful text; anything after it
       is padding written by the blockwrite layer. */
    long hdr_size = fsize;
    if (header_get(buf.data(), "HDR_SIZE", "%ld", &hdr_size) != 1) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file()::get HDR_SIZE\n");
        throw std::runtime_error("HDR_SIZE did not exist in header");
    }
    if (hdr_size < 0 || static_cast<long long>(hdr_size) > fsize) {
        fprintf(stderr,
                "jue::AsciiHeader::load_from_file() HDR_SIZE=%ld exceeds file size "
                "%ld\n",
                hdr_size,
                fsize);
        throw std::runtime_error("HDR_SIZE exceeds file size");
    }

    header_.assign(buf.data(), static_cast<size_t>(hdr_size));
}

void jue::AsciiHeader::load_from_str(const char* str)
{
    header_.assign(str);
}

void jue::AsciiHeader::append_from_str(const char* str)
{
    header_.append(str);
}

/* Shared implementation of the const get(): locate the keyword's line and
   vsscanf the text that follows it. */
namespace {
int get_impl(const std::string& hdr, const char* keyword, const char* format, va_list arg)
{
    const char* base = hdr.c_str();
    const char* key = jue::AsciiHeader::header_find(base, keyword);
    if (!key)
        return -1;
    size_t off = static_cast<size_t>(key - base);

    /* skip the keyword itself, then any whitespace */
    size_t value = hdr.find_first_of(jue::AsciiHeader::whitespace, off);
    if (value == std::string::npos)
        return -1;
    value = hdr.find_first_not_of(jue::AsciiHeader::whitespace, value);
    if (value == std::string::npos)
        return -1;

    return vsscanf(base + value, format, arg);
}
} // namespace

int jue::AsciiHeader::get(const char* keyword, const char* format, ...) const
{
    va_list arg;
    va_start(arg, format);
    int ret = get_impl(header_, keyword, format, arg);
    va_end(arg);
    return ret;
}

int jue::AsciiHeader::set(const char* keyword, const char* format, ...)
{
    /* Format the value into a buffer big enough for any reasonable value,
       growing if vsnprintf reports truncation. */
    std::vector<char> value(256);
    va_list arg;
    va_start(arg, format);
    int ret = vsnprintf(value.data(), value.size(), format, arg);
    va_end(arg);
    if (ret < 0) {
        fprintf(stderr, "jue::AsciiHeader::set(): vsnprintf error\n");
        return -1;
    }
    if (static_cast<size_t>(ret) >= value.size()) {
        value.resize(static_cast<size_t>(ret) + 1);
        va_start(arg, format);
        ret = vsnprintf(value.data(), value.size(), format, arg);
        va_end(arg);
        if (ret < 0) {
            fprintf(stderr, "jue::AsciiHeader::set(): vsnprintf error\n");
            return -1;
        }
    }

    /* Locate the insertion point: the keyword's line if present, otherwise
       the front of the DATA section, otherwise end of text. */
    size_t off = find(keyword);
    bool have_key = (off != std::string::npos);
    if (!have_key) {
        size_t data = header_.find("DATA\n");
        off = (data == std::string::npos) ? header_.length() : data;
    }

    /* Preserve the tail of the header: for a replaced keyword, everything
       from the end of its line (trailing comment included); for an
       insertion, the whole DATA section onwards. */
    std::string rest;
    if (have_key) {
        size_t eol = header_.find_first_of("#\n", off);
        if (eol != std::string::npos)
            rest = header_.substr(eol);
    } else if (off < header_.length()) {
        rest = header_.substr(off);
    }

    /* %-19s/%-20s padding matches the DADA column layout */
    header_.resize(off);
    std::string line = keyword;
    if (line.length() < 19)
        line.append(19 - line.length(), ' ');
    line += ' ';
    std::string val = value.data();
    if (val.length() < 20)
        val.append(20 - val.length(), ' ');
    line += val;
    line += "   ";
    header_.append(line);
    header_.append(rest);
    if (rest.empty())
        header_.append("\n");

    return 0;
}

int jue::AsciiHeader::del(const char* keyword)
{
    size_t off = find(keyword);
    if (off == std::string::npos)
        return -1;

    size_t eol = header_.find('\n', off);
    header_.erase(off, (eol == std::string::npos) ? std::string::npos : eol + 1 - off);
    return 0;
}

size_t jue::AsciiHeader::find(const char* keyword) const
{
    const char* base = header_.c_str();
    const char* key = header_find(base, keyword);
    if (!key)
        return std::string::npos;
    return static_cast<size_t>(key - base);
}

uint64_t jue::AsciiHeader::get_size_fd(int fd)
{
    uint64_t hdr_size = static_cast<uint64_t>(-1);

    std::vector<char> header(DEFAULT_HEADER_SIZE + 1);

    /* seek to start of file */
    lseek(fd, 0, SEEK_SET);

    /* read the header */
    ssize_t got = read(fd, header.data(), DEFAULT_HEADER_SIZE);
    if (got != DEFAULT_HEADER_SIZE) {
        fprintf(stderr,
                "jue::AsciiHeader::get_size_fd() read %zd of %d bytes from fd\n",
                got,
                DEFAULT_HEADER_SIZE);
    } else {
        header[DEFAULT_HEADER_SIZE] = '\0';
        /* check the actual HDR_SIZE in the header */
        long parsed = -1;
        if (jue::AsciiHeader::header_get(header.data(), "HDR_SIZE", "%ld", &parsed) ==
                1 &&
            parsed >= 0) {
            hdr_size = static_cast<uint64_t>(parsed);
        }
    }

    /* seek back to start of file */
    lseek(fd, 0, SEEK_SET);
    return hdr_size;
}

int jue::AsciiHeader::header_get(const char* static_hdr,
                                 const char* keyword,
                                 const char* format,
                                 ...)
{
    va_list arg;

    /* find the keyword */
    const char* key = jue::AsciiHeader::header_find(static_hdr, keyword);
    if (!key)
        return -1;

    /* find the value after the keyword */
    const char* value = key + strcspn(key, whitespace);

    /* parse the value */
    va_start(arg, format);
    int ret = vsscanf(value, format, arg);
    va_end(arg);

    return ret;
}

char* jue::AsciiHeader::header_find(const char* hdr, const char* keyword)
{
    const char* key = strstr(hdr, keyword);

    // keyword might be the very first word in header
    while (key > hdr) {
        // if preceded by a new line, return the found key
        if (((*(key - 1) == '\n') || (*(key - 1) == '\\')) &&
            ((*(key + strlen(keyword)) == '\t') || (*(key + strlen(keyword)) == ' ')))
            break;

        // otherwise, search again, starting one byte later
        key = strstr(key + 1, keyword);
    }
    return (char*)key;
}

long jue::AsciiHeader::filesize(const char* filename)
{
    struct stat statistics;
    if (stat(filename, &statistics) < 0) {
        fprintf(stderr, "jue::AsciiHeader::filesize() error stat(%s)\n", filename);
        return -1;
    }
    return (long)statistics.st_size;
}

/* Shared reader: fill `buffer` (capacity bufsz, NUL terminated) with up to
   bufsz-1 bytes of `filename`. */
namespace {
long read_file(const char* func, const char* filename, char* buffer, unsigned bufsz)
{
    if (bufsz == 0)
        return -1;

    long fsize = jue::AsciiHeader::filesize(filename);
    if (fsize < 0) {
        fprintf(stderr, "%s filesize(%s) %s\n", func, filename, strerror(errno));
        return -1;
    }

    size_t to_read = bufsz - 1;
    if (fsize < static_cast<long>(bufsz)) {
        to_read = static_cast<size_t>(fsize);
    }

    FILE* fptr = fopen(filename, "r");
    if (!fptr) {
        fprintf(stderr, "%s fopen(%s) %s\n", func, filename, strerror(errno));
        return -1;
    }

    size_t got = (to_read > 0) ? fread(buffer, 1, to_read, fptr) : 0;
    fclose(fptr);

    if (got != to_read) {
        fprintf(stderr, "%s fread() %zu of %zu bytes\n", func, got, to_read);
        return -1;
    }

    memset(buffer + to_read, '\0', bufsz - to_read);
    return 0;
}
} // namespace

long jue::AsciiHeader::fileread(const char* filename, char* buffer, unsigned bufsz)
{
    return read_file("jue::AsciiHeader::fileread()", filename, buffer, bufsz);
}

long jue::AsciiHeader::header_read(const char* filename, char* buffer, unsigned bufsz)
{
    return read_file("jue::AsciiHeader::header_read()", filename, buffer, bufsz);
}
