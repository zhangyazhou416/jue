/* Regression tests for IpcBuf blocking semantics.

   1. writer_blocks_without_reader  : with no reader attached, the writer
      fills the ring then blocks (backpressure) instead of overwriting.
   2. writer_advances_per_clear     : each buffer the reader clears
      releases exactly one more buffer for the writer (1:1, no more).
   3. reader_blocks_without_writer  : a reader on an empty ring blocks
      until the writer fills a buffer.
   4. no_deadlock_with_absent_reader: ring configured for 2 readers but
      only 1 attached — the pipeline must keep flowing past many wraps.
   5. hard_reset_clears_counters    : full/clear counters return to 0 and
      zero_next_write returns immediately afterwards.

   Synchronization is via pipes (writes smaller than PIPE_BUF are
   atomic) and poll() deadlines, so assertions only rely on generous
   time bounds. Run directly or through ctest.
*/
#include "smbuf/ipcbuf.hpp"

#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <string>

using namespace jue;

namespace {

const uint64_t NBUFS = 4;
const uint64_t BUFSZ = 1024;

double now_s()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Collect whatever arrives on fd within `seconds`; returns the bytes. */
std::string drain_pipe(int fd, double seconds)
{
    std::string out;
    char buf[256];
    struct pollfd pfd = {fd, POLLIN, 0};
    int ms = static_cast<int>(seconds * 1000);
    while (poll(&pfd, 1, ms) > 0) {
        int n = read(fd, buf, sizeof(buf));
        if (n <= 0)
            break;
        out.append(buf, n);
        ms = 50; /* further waits only close small gaps */
    }
    return out;
}

size_t count_lines(const std::string& s) { return std::count(s.begin(), s.end(), '\n'); }

/* Like drain_pipe, but observes the full window: quiet gaps do not end
   the collection early. Use for streams where a slow start (heavily
   loaded machine) must not be mistaken for a stall. */
std::string drain_pipe_full(int fd, double seconds)
{
    std::string out;
    char buf[256];
    struct pollfd pfd = {fd, POLLIN, 0};
    double deadline = now_s() + seconds;
    for (;;) {
        int ms = static_cast<int>((deadline - now_s()) * 1000);
        if (ms <= 0)
            break;
        if (poll(&pfd, 1, ms) > 0) {
            int n = read(fd, buf, sizeof(buf));
            if (n <= 0)
                break; /* EOF: producer exited */
            out.append(buf, n);
        }
    }
    return out;
}

bool child_alive(pid_t pid)
{
    int st;
    return waitpid(pid, &st, WNOHANG) == 0;
}

void reap(pid_t pid)
{
    int st;
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
}

#define FAIL(msg)                                                              \
    do {                                                                       \
        fprintf(stderr, "FAIL %s:%d: %s\n", __func__, __LINE__, msg);          \
        fail = 1;                                                              \
        goto out;                                                              \
    } while (0)

/* ------------------------------------------------------------------ */
/* 1 + 2: writer backpressure, then 1:1 advance per cleared buffer    */
/* ------------------------------------------------------------------ */
int test_writer_backpressure(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t w = -1;
    IpcBuf ring, br;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    w = fork();
    if (w == 0) { /* ---- writer child ---- */
        close(fds[0]);
        IpcBuf bw;
        if (bw.connect(key) < 0)
            _exit(10);
        if (bw.lock_write() < 0)
            _exit(11);
        for (uint64_t n = 0;; ++n) {
            char* b = bw.get_next_write();
            if (!b)
                _exit(12);
            memcpy(b, &n, sizeof(n));
            if (bw.mark_filled(BUFSZ) < 0)
                _exit(13);
            if (write(fds[1], "ADV\n", 4) < 0)
                _exit(14);
        }
    }
    close(fds[1]);

    /* 1: ring fills (NBUFS fills), then the writer must block */
    if (count_lines(drain_pipe(fds[0], 2.0)) != NBUFS)
        FAIL("writer did not fill the ring");
    if (!drain_pipe(fds[0], 0.5).empty())
        FAIL("writer advanced past a full ring with no reader");
    if (!child_alive(w))
        FAIL("writer died instead of blocking");

    /* 2: reader joins; each cleared buffer releases exactly one more */
    if (br.connect(key) < 0)
        FAIL("reader connect");
    if (br.lock_read() < 0)
        FAIL("reader lock");

    for (int i = 0; i < 2; ++i) {
        usleep(150000);
        uint64_t bytes = 0;
        char* b = br.get_next_read(&bytes);
        if (!b || bytes != BUFSZ)
            FAIL("reader got no data");
        uint64_t seq = 0;
        memcpy(&seq, b, sizeof(seq));
        if (seq != (uint64_t)i)
            FAIL("reader saw wrong sequence number");
        if (br.mark_cleared() < 0)
            FAIL("mark_cleared");
    }

    if (count_lines(drain_pipe(fds[0], 1.0)) != 2)
        FAIL("writer did not advance exactly once per cleared buffer");
    if (!drain_pipe(fds[0], 0.5).empty())
        FAIL("writer advanced without a matching clear");
    if (!child_alive(w))
        FAIL("writer died instead of blocking");

    br.unlock_read();

out:
    if (w > 0)
        reap(w);
    if (fds[0] >= 0)
        close(fds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 3: reader blocks on an empty ring until the writer produces        */
/* ------------------------------------------------------------------ */
int test_reader_blocks_without_writer(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t r = -1;
    IpcBuf ring, pw;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    r = fork();
    if (r == 0) { /* ---- reader child ---- */
        close(fds[0]);
        IpcBuf br;
        if (br.connect(key) < 0)
            _exit(10);
        if (br.lock_read() < 0)
            _exit(11);
        uint64_t bytes = 0;
        char* b = br.get_next_read(&bytes); /* must block until data */
        if (!b || bytes != BUFSZ)
            _exit(12);
        uint64_t seq = 99;
        memcpy(&seq, b, sizeof(seq));
        if (seq != 0)
            _exit(13);
        if (write(fds[1], "GOT\n", 4) < 0)
            _exit(14);
        _exit(0);
    }
    close(fds[1]);

    usleep(300000);
    if (!child_alive(r))
        FAIL("reader returned from an empty ring");
    if (!drain_pipe(fds[0], 0.2).empty())
        FAIL("reader produced data from an empty ring");

    /* Writer joins and produces one buffer. */
    if (pw.connect(key) < 0)
        FAIL("writer connect");
    if (pw.lock_write() < 0)
        FAIL("writer lock");
    {
        uint64_t zero = 0;
        char* b = pw.get_next_write();
        if (!b)
            FAIL("get_next_write");
        memcpy(b, &zero, sizeof(zero));
        if (pw.mark_filled(BUFSZ) < 0)
            FAIL("mark_filled");
    }

    if (drain_pipe(fds[0], 2.0).find("GOT") == std::string::npos)
        FAIL("reader never woke up");

    {
        int st = 0;
        waitpid(r, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            FAIL("reader child exited badly");
        r = -1;
    }

    pw.unlock_write();

out:
    if (r > 0)
        reap(r);
    if (fds[0] >= 0)
        close(fds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 4: ring configured for 2 readers, only 1 attaches — no deadlock    */
/* ------------------------------------------------------------------ */
int test_absent_reader_no_deadlock(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t w = -1, r = -1;
    IpcBuf ring;

    if (ring.create(key, NBUFS, BUFSZ, 2) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    w = fork();
    if (w == 0) { /* ---- writer child ---- */
        close(fds[0]);
        IpcBuf bw;
        if (bw.connect(key) < 0)
            _exit(10);
        if (bw.lock_write() < 0)
            _exit(11);
        for (uint64_t n = 0;; ++n) {
            char* b = bw.get_next_write();
            if (!b)
                _exit(12);
            if (bw.mark_filled(BUFSZ) < 0)
                _exit(13);
            if (write(fds[1], "ADV\n", 4) < 0)
                _exit(14);
        }
    }
    close(fds[1]);

    r = fork();
    if (r == 0) { /* ---- the only reader (slot 2 is never taken) ---- */
        IpcBuf br;
        if (br.connect(key) < 0)
            _exit(10);
        if (br.lock_read() < 0)
            _exit(11);
        for (int i = 0; i < 400; ++i) { /* ~2 s at 5 ms/block */
            usleep(5000);
            uint64_t bytes = 0;
            char* b = br.get_next_read(&bytes);
            if (!b)
                _exit(12);
            if (br.mark_cleared() < 0)
                _exit(13);
        }
        _exit(0);
    }

    /* Writer must wrap well past the ring size: with the old code it
       stalled forever on the never-attached second reader. */
    {
        std::string s = drain_pipe_full(fds[0], 3.5);
        if (count_lines(s) < NBUFS * 3) {
            fprintf(stderr,
                    "  diagnostics: fills=%zu writer_alive=%d reader_alive=%d\n",
                    count_lines(s),
                    child_alive(w),
                    child_alive(r));
            FAIL("writer stalled with an absent configured reader");
        }
    }

out:
    /* Report child exit codes: a silent _exit(1x) in a child is the
       other way this scenario can fail, and it is invisible otherwise. */
    if (fail) {
        int st;
        if (waitpid(w, &st, WNOHANG) > 0)
            fprintf(stderr,
                    "  writer child: %s (%d)\n",
                    WIFEXITED(st) ? "exited" : "signaled",
                    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
        if (waitpid(r, &st, WNOHANG) > 0)
            fprintf(stderr,
                    "  reader child: %s (%d)\n",
                    WIFEXITED(st) ? "exited" : "signaled",
                    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
    }
    if (r > 0)
        reap(r);
    if (w > 0)
        reap(w);
    if (fds[0] >= 0)
        close(fds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 5: hard_reset wipes the occupancy counters                         */
/* ------------------------------------------------------------------ */
int test_hard_reset_clears_counters(key_t key)
{
    int fail = 0;
    IpcBuf ring, bw, br;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (bw.connect(key) < 0 || bw.lock_write() < 0)
        FAIL("writer setup");

    for (int i = 0; i < 3; ++i) {
        if (!bw.get_next_write() || bw.mark_filled(BUFSZ) < 0)
            FAIL("fill");
    }

    if (br.connect(key) < 0 || br.lock_read() < 0)
        FAIL("reader setup");
    {
        uint64_t bytes = 0;
        if (!br.get_next_read(&bytes) || br.mark_cleared() < 0)
            FAIL("read one");
    }

    if (bw.get_nfull() == 0 || bw.get_nclear() == 0)
        FAIL("precondition: counters should be non-zero");

    if (bw.hard_reset() < 0)
        FAIL("hard_reset");
    if (bw.get_nfull() != 0 || bw.get_nclear() != 0)
        FAIL("hard_reset left stale counters");

    /* zero_next_write on a freshly reset ring must return immediately
       (it used to wait forever for a clear ticket). */
    {
        double t0 = now_s();
        if (bw.zero_next_write() < 0)
            FAIL("zero_next_write");
        if (now_s() - t0 > 1.0)
            FAIL("zero_next_write blocked on a fresh ring");
    }

    br.unlock_read();
    bw.unlock_write();

out:
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

void on_alarm(int) { _exit(99); }

} // namespace

int main()
{
    signal(SIGALRM, on_alarm);
    alarm(120); /* whole-suite watchdog */

    /* Unique-per-run keys to avoid clashing with live dada rings. */
    key_t base = static_cast<key_t>(0x48000000 | (getpid() & 0xffff));

    struct {
        const char* name;
        int (*fn)(key_t);
    } tests[] = {
        {"writer_blocks_without_reader", test_writer_backpressure},
        {"reader_blocks_without_writer", test_reader_blocks_without_writer},
        {"absent_reader_no_deadlock", test_absent_reader_no_deadlock},
        {"hard_reset_clears_counters", test_hard_reset_clears_counters},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int rc = tests[i].fn(base + static_cast<key_t>(i * 0x10000));
        printf("%-32s %s\n", tests[i].name, rc ? "FAIL" : "PASS");
        if (rc)
            failed = 1;
    }
    return failed;
}
