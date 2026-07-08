#include "clients/asciiheader.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

const char* jue::AsciiHeader::whitespace = " \t\n";

jue::AsciiHeader::AsciiHeader()
{
    header_size = DEFAULT_HEADER_SIZE;
    header = (char*)malloc(header_size);
    header[0] = '\0';
}

jue::AsciiHeader::AsciiHeader(uint32_t nbytes)
{
    header_size = nbytes;
    header = (char*)malloc(header_size);
    header[0] = '\0';
}

jue::AsciiHeader::AsciiHeader(const AsciiHeader& obj)
{
    header_size = obj.get_header_size();
    header = (char*)malloc(header_size);
    strcpy(header, obj.raw());
}

jue::AsciiHeader::~AsciiHeader()
{
    if (header)
        free(header);
    header = 0;
}

void jue::AsciiHeader::clone(const AsciiHeader& obj)
{
    if (header_size != obj.get_header_size()) {
        if (header)
            free(header);
        header_size = obj.get_header_size();
        header = (char*)malloc(header_size);
    }
    strcpy(header, obj.raw());
}

void jue::AsciiHeader::resize(uint32_t new_size)
{
    if (new_size > header_size) {
        if (new_size % DEFAULT_HEADER_SIZE)
            new_size = (((new_size / DEFAULT_HEADER_SIZE) + 1) * DEFAULT_HEADER_SIZE);
        header = (char*)realloc(header, new_size);
        if (!header) {
            fprintf(stderr, "jue::AsciiHeader::resize()::realloc\n");
            throw std::runtime_error("could not allocate memory for header");
        }
        header_size = new_size;
    }
}

uint32_t jue::AsciiHeader::get_header_size() const { return header_size; }

uint32_t jue::AsciiHeader::get_header_length() const { return strlen(header); }

void jue::AsciiHeader::load_from_file(const char* filename)
{
    /* the size of the header must be read form parameter */
    unsigned header_size_guess = 4096;
    if (header_size_guess > header_size) {
        resize(header_size_guess);
    }

    if (jue::AsciiHeader::header_read(filename, header, header_size) < 0) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file()::header_read\n");
        throw std::runtime_error("could not read header from file");
    }

    unsigned actual_header_size;
    if (get("HDR_SIZE", "%u", &actual_header_size) != 1) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file()::get\n");
        throw std::runtime_error("HDR_SIZE did not exist in header");
    }

    if (actual_header_size > header_size) {
        resize(actual_header_size);
    }

    if (jue::AsciiHeader::fileread(filename, header, actual_header_size) < 0) {
        fprintf(stderr, "jue::AsciiHeader::load_from_file()::fileread\n");
        throw std::runtime_error("could not read reader from file");
    }
}

void jue::AsciiHeader::load_from_str(const char* str)
{
    uint32_t str_length = strlen(str) + 1;
    if (str_length > header_size) {
        resize(str_length);
    }
    strcpy(header, str);
}

void jue::AsciiHeader::append_from_str(const char* str)
{
    uint32_t str_length = strlen(str) + strlen(header) + 1;
    if (str_length > header_size) {
        resize(str_length);
    }
    strcat(header, str);
}

int jue::AsciiHeader::get(const char* keyword, const char* format, ...) const
{
    va_list arg;

    char* value = 0;
    int ret = 0;

    /* find the keyword */
    char* key = find(keyword);
    if (!key)
        return -1;

    /* find the value after the keyword */
    value = key + strcspn(key, whitespace);

    /* parse the value */
    va_start(arg, format);
    ret = vsscanf(value, format, arg);
    va_end(arg);

    return ret;
}

int jue::AsciiHeader::get(const char* keyword, const char* format, ...)
{
    va_list arg;

    char* value = 0;
    int ret = 0;

    /* find the keyword */
    char* key = find(keyword);
    if (!key)
        return -1;

    /* find the value after the keyword */
    value = key + strcspn(key, whitespace);

    /* parse the value */
    va_start(arg, format);
    ret = vsscanf(value, format, arg);
    va_end(arg);

    return ret;
}

int jue::AsciiHeader::set(const char* keyword, const char* format, ...)
{
    va_list arg;

    char value[DEFAULT_HEADER_SIZE];
    char* eol = 0;
    char* dup = 0;

    int ret = 0;

    /* find the keyword (also the insertion point) */
    char* key = find(keyword);

    if (key) {
        /* if the keyword is present, find the first '#' or '\n' to follow it */
        eol = key + strcspn(key, "#\n");
    } else {
        /* if the keyword is not present, append to the end, before "DATA" */
        eol = strstr(header, "DATA\n");
        if (eol) {
            /* insert in front of DATA */
            key = eol;
        } else {
            /* insert at end of string */
            key = header + strlen(header);
        }
    }

    va_start(arg, format);
    ret = vsnprintf(value, DEFAULT_HEADER_SIZE, format, arg);
    va_end(arg);

    if (ret < 0) {
        fprintf(stderr, "jue::AsciiHeader::set()\n");
        perror("error vsnprintf\n");
        return -1;
    }

    if (eol) {
        /* make a copy */
        dup = strdup(eol);
    }

    /* %Xs dictates only a minum string length */
    if (sprintf(key, "%-19s %-20s   ", keyword, value) < 0) {
        if (dup)
            free(dup);
        fprintf(stderr, "jue::AsciiHeader::sprintf()\n");
        perror("error sprintf\n");
        return -1;
    }

    if (dup) {
        strcat(key, dup);
        free(dup);
    } else {
        strcat(key, "\n");
    }

    return 0;
}

int jue::AsciiHeader::del(const char* keyword)
{
    /* find the keyword (also the delete from point) */
    char* key = find(keyword);

    /* if the keyword is present, find the first '#' or '\n' to follow it */
    if (key) {
        char* eol = key + strcspn(key, "\n") + 1;
        /* make a copy of everything after the end of the key we are deleting */
        char* dup = strdup(eol);

        if (dup) {
            key[0] = '\0';
            strcat(header, dup);
            free(dup);
            return 0;
        } else {
            return -1;
        }
    } else {
        return -1;
    }
}

char* jue::AsciiHeader::find(const char* keyword)
{
    return jue::AsciiHeader::header_find(header, keyword);
}

char* jue::AsciiHeader::find(const char* keyword) const
{
    return jue::AsciiHeader::header_find(header, keyword);
}

uint64_t jue::AsciiHeader::get_size_fd(int fd)
{
    uint32_t hdr_size = -1;
    char* header = (char*)malloc(DEFAULT_HEADER_SIZE + 1);
    if (!header) {
        fprintf(stderr,
                "jue::AsciiHeader::get_size_fd() failed to allocate %d bytes\n",
                DEFAULT_HEADER_SIZE + 1);
    } else {
        /* seek to start of file */
        lseek(fd, 0, SEEK_SET);

        /* read the header */
        uint32_t ret = read(fd, header, DEFAULT_HEADER_SIZE);
        if (ret != DEFAULT_HEADER_SIZE) {
            fprintf(stderr,
                    "jue::AsciiHeader::get_size_fd() failed read %d bytes from file\n",
                    DEFAULT_HEADER_SIZE + 1);
        } else {
            /* check the actual HDR_SZIE in the header */
            if (jue::AsciiHeader::header_get(header, "HDR_SIZE", "%ld", &hdr_size) !=
                -1) {
                hdr_size = -1;
            }
        }

        /* seek back to start of file */
        lseek(fd, 0, SEEK_SET);
        free(header);
    }

    return hdr_size;
}

int jue::AsciiHeader::header_get(const char* static_hdr,
                                 const char* keyword,
                                 const char* format,
                                 ...)
{
    va_list arg;

    char* value = 0;
    int ret = 0;

    /* find the keyword */
    char* key = jue::AsciiHeader::header_find(static_hdr, keyword);
    if (!key)
        return -1;

    /* find the value after the keyword */
    value = key + strcspn(key, whitespace);

    /* parse the value */
    va_start(arg, format);
    ret = vsscanf(value, format, arg);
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

long jue::AsciiHeader::fileread(const char* filename, char* buffer, unsigned bufsz)
{
    FILE* fptr = 0;
    long fsize = filesize(filename);

    if (fsize < 0) {
        fprintf(stderr,
                "jue::AsciiHeader::fileread() filesize(%s) %s\n",
                filename,
                strerror(errno));
        return -1;
    }

    size_t to_read = bufsz - 1;
    if (fsize < bufsz) {
        to_read = fsize;
    }

    fptr = fopen(filename, "r");
    if (!fptr) {
        fprintf(stderr,
                "jue::AsciiHeader::fileread() fopen(%s) %s\n",
                filename,
                strerror(errno));
        fclose(fptr);
        return -1;
    }

    if (fread(buffer, to_read, 1, fptr) != 1) {
        fprintf(stderr, "jue::AsciiHeader::fileread() fread()\n");
        fclose(fptr);
        return -1;
    }

    fclose(fptr);
    memset(buffer + to_read, '\0', bufsz - to_read);

    return 0;
}

/* read only bufsz bytes from the filename */
long jue::AsciiHeader::header_read(const char* filename, char* buffer, unsigned bufsz)
{
    FILE* fptr = 0;
    long fsize = filesize(filename);

    if (fsize < 0) {
        fprintf(stderr,
                "jue::AsciiHeader::header_read() filesize(%s) %s\n",
                filename,
                strerror(errno));
        return -1;
    }

    size_t to_read = bufsz - 1;
    if (fsize < bufsz) {
        to_read = fsize;
    }

    fptr = fopen(filename, "r");
    if (!fptr) {
        fprintf(stderr,
                "jue::AsciiHeader::header_read() fopen(%s) %s\n",
                filename,
                strerror(errno));
        fclose(fptr);
        return -1;
    }

    if (fread(buffer, to_read, 1, fptr) != 1) {
        fprintf(stderr, "jue::AsciiHeader::header_read() fread()\n");
        fclose(fptr);
        return -1;
    }

    fclose(fptr);
    memset(buffer + to_read, '\0', bufsz - to_read);

    return 0;
}