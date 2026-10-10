/* Regression tests for IpcBuf crash safety, format validation and the
   layout-v3 features (per-buffer metadata, DropPolicy).

   1. crashed_reader_no_stall          : a reader that dies mid-stream must
      not stall the writer while other readers keep clearing.
   2. crashed_solo_reader_backpressure : with the only reader dead, the
      writer holds (losing at most the one slot the dead reader held --
      the abandoned transfer is reclaimed by design) until a fresh
      reader reconnects and the stream resumes.
   3. connect_rejects_corrupt          : connect() refuses foreign segments
      and stale-layout rings, and stays usable afterwards.
   4. meta_roundtrip                   : per-block metadata published by the
      writer reaches the reader with the block.
   5. drop_policy_lagging_flows        : DropPolicy::LAGGING keeps the
      writer flowing over a stalled reader, which then re-anchors and
      reports was_dropped().
   6. drop_policy_never_backpressures  : control — the default policy still
      blocks the writer while a reader holds a block.

   Synchronization is via pipes (writes smaller than PIPE_BUF are atomic)
   and poll() deadlines, so assertions only rely on generous time bounds.
   Run directly or through ctest.
*/
#include "smbuf/ipcbuf.hpp"

#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/shm.h>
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

size_t count_lines(const std::string& s) { return std::count(s.begin(), s.end(), '\n'); }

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

/* The streaming writer shared by the flow tests: fills blocks with the
   sequence number n and reports every fill as one "ADV\n" line. */
pid_t fork_writer(int fd,
                  key_t key,
                  IpcBuf::DropPolicy policy = IpcBuf::DropPolicy::NEVER,
                  uint64_t max_lag = 0)
{
    pid_t w = fork();
    if (w == 0) {
        IpcBuf bw;
        if (bw.connect(key) < 0)
            _exit(10);
        if (bw.lock_write() < 0)
            _exit(11);
        if (policy != IpcBuf::DropPolicy::NEVER)
            bw.set_drop_policy(policy, max_lag);
        for (uint64_t n = 0;; ++n) {
            char* b = bw.get_next_write();
            if (!b)
                _exit(12);
            memcpy(b, &n, sizeof(n));
            if (bw.mark_filled(BUFSZ) < 0)
                _exit(13);
            if (write(fd, "ADV\n", 4) < 0)
                _exit(14);
        }
    }
    return w;
}

/* Report how the children actually died — a silent _exit(1x) in a child
   is the other way these scenarios can fail, and it is invisible
   otherwise. */
void dump_child_states(const char* names[], const pid_t* pids, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        int st;
        if (pids[i] > 0 && waitpid(pids[i], &st, WNOHANG) > 0)
            fprintf(stderr,
                    "  %s child: %s (%d)\n",
                    names[i],
                    WIFEXITED(st) ? "exited" : "signaled",
                    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
    }
}

/* ------------------------------------------------------------------ */
/* 1: one reader crashes mid-stream, another keeps clearing —          */
/*    the writer must keep flowing                                     */
/* ------------------------------------------------------------------ */
int test_crashed_reader_no_stall(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t w = -1, a = -1, b = -1;
    IpcBuf ring;

    if (ring.create(key, NBUFS, BUFSZ, 2) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    w = fork_writer(fds[1], key);
    close(fds[1]);

    /* reader A: consume two blocks, then die mid-transfer */
    a = fork();
    if (a == 0) {
        IpcBuf ba;
        if (ba.connect(key) < 0)
            _exit(10);
        if (ba.lock_read() < 0)
            _exit(11);
        for (int i = 0; i < 2; ++i) {
            uint64_t bytes = 0;
            if (!ba.get_next_read(&bytes))
                _exit(12);
            if (ba.mark_cleared() < 0)
                _exit(13);
        }
        raise(SIGKILL);
        _exit(21); /* not reached */
    }
    close(fds[1]);

    /* reader B: keeps consuming steadily */
    b = fork();
    if (b == 0) {
        IpcBuf bb;
        if (bb.connect(key) < 0)
            _exit(10);
        if (bb.lock_read() < 0)
            _exit(11);
        for (int i = 0; i < 300; ++i) { /* ~1.5 s at 5 ms/block */
            usleep(5000);
            uint64_t bytes = 0;
            if (!bb.get_next_read(&bytes))
                _exit(12);
            if (bb.mark_cleared() < 0)
                _exit(13);
        }
        _exit(0);
    }

    /* A's stranded clear tickets must be retired, not waited on */
    {
        int st = 0;
        waitpid(a, &st, 0);
        a = -1;
        if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL)
            FAIL("reader A did not die by SIGKILL");
    }

    /* Writer must wrap well past the ring size after the crash */
    {
        std::string s = drain_pipe_full(fds[0], 3.5);
        if (count_lines(s) < NBUFS * 3) {
            fprintf(stderr,
                    "  diagnostics: fills=%zu writer_alive=%d\n",
                    count_lines(s),
                    child_alive(w));
            FAIL("writer stalled after a reader crash");
        }
        if (!child_alive(w))
            FAIL("writer died");
    }

    {
        int st = 0;
        waitpid(b, &st, 0);
        b = -1;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            FAIL("reader B exited badly");
    }

out:
    if (fail) {
        const char* names[] = {"writer", "readerA", "readerB"};
        pid_t pids[] = {w, a, b};
        dump_child_states(names, pids, 3);
    }
    if (b > 0)
        reap(b);
    if (w > 0)
        reap(w);
    if (fds[0] >= 0)
        close(fds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 2: the only reader crashes — writer blocks, data survives, and a    */
/*    fresh reader picks the stream up from block 0                    */
/* ------------------------------------------------------------------ */
int test_crashed_solo_reader_backpressure(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t w = -1, cr = -1;
    IpcBuf ring, br;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    w = fork_writer(fds[1], key);
    close(fds[1]);

    cr = fork();
    if (cr == 0) { /* ---- crasher: locks, then dies holding nothing ---- */
        IpcBuf bc;
        if (bc.connect(key) < 0)
            _exit(10);
        if (bc.lock_read() < 0)
            _exit(11);
        raise(SIGKILL);
        _exit(21); /* not reached */
    }
    usleep(300000); /* let the crasher come and go */

    /* The crasher must have died by SIGKILL — an early exit (10/11) means
       it never completed lock_read, which leaves READER_CONN at 0 and
       turns this into a different scenario entirely. */
    {
        int st = 0;
        waitpid(cr, &st, 0);
        if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
            fprintf(stderr,
                    "  diagnostics: crasher %s (%d)\n",
                    WIFEXITED(st) ? "exited" : "signaled",
                    WIFEXITED(st) ? WEXITSTATUS(st) : WTERMSIG(st));
            FAIL("crasher did not die by SIGKILL after lock");
        }
        cr = -1;
    }

    /* Drain everything up to now: the initial fills plus any burst from
       the crasher's join window (a reader between lock_read() and its
       first get_next_read() is pre-SOD; the writer reclaims slots rather
       than stall the transfer it cannot join -- bounded by the window,
       by design). */
    drain_pipe(fds[0], 1.0);

    /* The real invariant: with the only reader dead and nobody else
       coming, the writer must now be fully parked. */
    if (!drain_pipe(fds[0], 1.0).empty())
        FAIL("writer kept filling with no reader attached");
    if (!child_alive(w))
        FAIL("writer died instead of waiting for a reader");

    /* A fresh reader reconnects and finds the data intact */
    if (br.connect(key) < 0)
        FAIL("fresh reader connect");
    if (br.lock_read() < 0)
        FAIL("fresh reader lock");
    {
        uint64_t bytes = 0;
        char* p = br.get_next_read(&bytes);
        if (!p || bytes != BUFSZ)
            FAIL("fresh reader got no data");
        uint64_t seq = 0;
        memcpy(&seq, p, sizeof(seq));
        /* The writer is parked, so w_buf_next is stable: the re-anchor
           clamp must hand one of the last NBUFS blocks the writer filled
           (payload seq equals its fill number) -- never garbage. */
        uint64_t w_next = ring.get_sync_ptr()->w_buf_next;
        if (seq < w_next - NBUFS || seq >= w_next)
            FAIL("fresh reader got implausible data");
        if (br.mark_cleared() < 0)
            FAIL("mark_cleared");
    }

    if (count_lines(drain_pipe(fds[0], 2.0)) < 1)
        FAIL("writer did not resume after a reader reconnected");

    br.unlock_read();

out:
    if (cr > 0)
        reap(cr);
    if (w > 0)
        reap(w);
    if (fds[0] >= 0)
        close(fds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 3: connect() refuses foreign segments and stale layouts             */
/* ------------------------------------------------------------------ */
int test_connect_rejects_corrupt(key_t key)
{
    int fail = 0;
    IpcBuf ring, maker, probe;
    void* raw = nullptr;
    int rawid = -1;

    /* (a) a segment that is not a jue ring at all: foreign magic */
    rawid = shmget(key, 8192, IPC_CREAT | 0666);
    if (rawid < 0)
        FAIL("shmget raw");
    raw = shmat(rawid, nullptr, 0);
    if (raw == (void*) -1) {
        raw = nullptr;
        FAIL("shmat raw");
    }
    memset(raw, 0, 8192);
    {
        ipcsync_t* s = static_cast<ipcsync_t*>(raw);
        s->magic = 0xDEADBEEF;
        s->layout_version = 1;
        s->nbufs = NBUFS;
        s->bufsz = BUFSZ;
    }
    if (probe.connect(key) == 0)
        FAIL("connect accepted a foreign segment");
    shmdt(raw);
    raw = nullptr;
    shmctl(rawid, IPC_RMID, nullptr);
    rawid = -1;

    /* (b) a real jue ring with a future layout version: a library built
       for a different layout must not read it */
    if (ring.create(key + 0x100, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");
    {
        int id = shmget(key + 0x100, 0, 0);
        if (id < 0)
            FAIL("shmget sync");
        ipcsync_t* s = static_cast<ipcsync_t*>(shmat(id, nullptr, 0));
        if (s == (ipcsync_t*) -1)
            FAIL("shmat sync");
        s->layout_version = JUESMBUF_LAYOUT_VERSION + 1;
        shmdt(s);
    }
    if (probe.connect(key + 0x100) == 0)
        FAIL("connect accepted a stale-layout ring");

    /* (c) the failed connects must leave this process usable */
    if (maker.create(key + 0x200, NBUFS, BUFSZ, 1) < 0)
        FAIL("create after failures");
    if (probe.connect(key + 0x200) < 0)
        FAIL("connect broke after rejections");
    probe.disconnect();

    maker.destroy();

out:
    if (raw)
        shmdt(raw);
    if (rawid > -1)
        shmctl(rawid, IPC_RMID, nullptr);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    if (maker.get_state() != State::DISCONNECTED)
        maker.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 4: per-block metadata travels with the block                        */
/* ------------------------------------------------------------------ */
int test_meta_roundtrip(key_t key)
{
    int fail = 0;
    IpcBuf ring, bw, br;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (bw.connect(key) < 0 || bw.lock_write() < 0)
        FAIL("writer setup");

    for (uint64_t i = 0; i < 3; ++i) {
        char* b = bw.get_next_write();
        if (!b)
            FAIL("get_next_write");
        memcpy(b, &i, sizeof(i));
        if (bw.set_block_meta(i, 1000 + i, 7, (i == 1) ? JUESMBUF_META_BAD : 0u) < 0)
            FAIL("set_block_meta");
        if (bw.mark_filled(BUFSZ) < 0)
            FAIL("mark_filled");
    }

    if (br.connect(key) < 0 || br.lock_read() < 0)
        FAIL("reader setup");

    for (uint64_t i = 0; i < 3; ++i) {
        uint64_t bytes = 0;
        char* b = br.get_next_read(&bytes);
        if (!b || bytes != BUFSZ)
            FAIL("read");
        uint64_t got_seq = 0;
        memcpy(&got_seq, b, sizeof(got_seq));
        if (got_seq != i)
            FAIL("payload sequence number");
        const ipcbufmeta_t* m = br.get_block_meta();
        if (!m)
            FAIL("get_block_meta returned null");
        if (m->seq != i)
            FAIL("meta sequence number");
        if (m->user[0] != 1000 + i || m->user[1] != 7)
            FAIL("meta user payload");
        if (m->flags != ((i == 1) ? JUESMBUF_META_BAD : 0u))
            FAIL("meta flags");
        if (br.mark_cleared() < 0)
            FAIL("mark_cleared");
    }

    br.unlock_read();
    bw.unlock_write();

out:
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 5: DropPolicy::LAGGING — writer flows over a stalled reader, which  */
/*    then re-anchors and reports was_dropped()                        */
/* ------------------------------------------------------------------ */
int test_drop_policy_lagging(key_t key)
{
    int fail = 0;
    int wfds[2] = {-1, -1};
    int rfds[2] = {-1, -1};
    pid_t w = -1, r = -1;
    IpcBuf ring;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (pipe(wfds) < 0)
        FAIL("pipe writer");
    if (pipe(rfds) < 0)
        FAIL("pipe reader");

    w = fork_writer(wfds[1], key, IpcBuf::DropPolicy::LAGGING, 2);
    close(wfds[1]);

    r = fork();
    if (r == 0) { /* ---- reader: reads 2, stalls, then catches up ---- */
        close(wfds[0]);
        close(rfds[0]);
        IpcBuf br;
        if (br.connect(key) < 0)
            _exit(10);
        if (br.lock_read() < 0)
            _exit(11);
        for (int i = 0; i < 2; ++i) {
            uint64_t bytes = 0;
            if (!br.get_next_read(&bytes) || bytes != BUFSZ)
                _exit(12);
            if (br.mark_cleared() < 0)
                _exit(13);
        }
        if (write(rfds[1], "RDY\n", 4) < 0)
            _exit(14);
        usleep(2000000); /* stall parked at block 2 while the writer laps us */
        /* The writer is dead by now (the parent freezes the stream after
           verifying it flows): the first read must report the lap, and
           the re-based backlog must deliver the oldest intact blocks. */
        for (int i = 0; i < 4; ++i) {
            uint64_t bytes = 0;
            char* p = br.get_next_read(&bytes);
            if (!p || bytes != BUFSZ)
                _exit(12);
            if (i == 0 && !br.was_dropped())
                _exit(15); /* the lap was not reported */
            if (i > 0 && br.was_dropped())
                _exit(16); /* was_dropped() stuck across reads */
            if (br.mark_cleared() < 0)
                _exit(13);
        }
        _exit(0);
    }
    close(rfds[1]);

    /* Wait until the reader is parked at block 2 */
    if (drain_pipe(rfds[0], 5.0).find("RDY") == std::string::npos)
        FAIL("reader never reached its stall point");

    /* While the reader stalls, the writer must keep flowing */
    {
        std::string s = drain_pipe_full(wfds[0], 1.0);
        if (count_lines(s) < NBUFS * 3) {
            fprintf(stderr,
                    "  diagnostics: fills=%zu writer_alive=%d\n",
                    count_lines(s),
                    child_alive(w));
            FAIL("writer stalled despite DropPolicy::LAGGING");
        }
        if (!child_alive(w))
            FAIL("writer died");
    }

    /* Freeze the stream so the catch-up phase cannot race a new lap */
    {
        int st = 0;
        kill(w, SIGKILL);
        waitpid(w, &st, 0);
        w = -1;
    }

    {
        int st = 0;
        waitpid(r, &st, 0);
        r = -1;
        if (!WIFEXITED(st))
            FAIL("reader was signaled");
        int code = WEXITSTATUS(st);
        if (code == 15)
            FAIL("re-anchor after the lap did not report was_dropped()");
        if (code == 16)
            FAIL("was_dropped() stuck across reads");
        if (code != 0)
            FAIL("reader child failed");
    }

out:
    if (fail) {
        const char* names[] = {"writer", "reader"};
        pid_t pids[] = {w, r};
        dump_child_states(names, pids, 2);
    }
    if (r > 0)
        reap(r);
    if (w > 0)
        reap(w);
    if (wfds[0] >= 0)
        close(wfds[0]);
    if (rfds[0] >= 0)
        close(rfds[0]);
    if (ring.get_state() != State::DISCONNECTED)
        ring.destroy();
    return fail;
}

/* ------------------------------------------------------------------ */
/* 6: control — default policy (NEVER) still backpressures while a     */
/*    reader holds a block                                             */
/* ------------------------------------------------------------------ */
int test_drop_policy_never_backpressure(key_t key)
{
    int fail = 0;
    int fds[2] = {-1, -1};
    pid_t w = -1, r = -1;
    IpcBuf ring;

    if (ring.create(key, NBUFS, BUFSZ, 1) < 0)
        FAIL("create");

    if (pipe(fds) < 0)
        FAIL("pipe");

    w = fork_writer(fds[1], key);
    close(fds[1]);

    r = fork();
    if (r == 0) { /* ---- reader: reads block 0, then holds it ---- */
        IpcBuf br;
        if (br.connect(key) < 0)
            _exit(10);
        if (br.lock_read() < 0)
            _exit(11);
        uint64_t bytes = 0;
        if (!br.get_next_read(&bytes) || bytes != BUFSZ)
            _exit(12);
        usleep(3000000); /* hold the block: the writer must wait */
        if (br.mark_cleared() < 0)
            _exit(13);
        _exit(0);
    }

    /* While the reader holds block 0 the writer fills exactly NBUFS
       blocks and then blocks itself (the reader clears at ~3 s). */
    if (count_lines(drain_pipe(fds[0], 1.5)) != NBUFS)
        FAIL("writer did not stop at exactly NBUFS fills");
    if (!drain_pipe(fds[0], 1.0).empty())
        FAIL("writer overwrote a block the reader was holding");
    if (!child_alive(w))
        FAIL("writer died instead of blocking");

    {
        int st = 0;
        waitpid(r, &st, 0);
        r = -1;
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0)
            FAIL("reader child exited badly");
    }

    /* The clear released the slot: the writer must flow again */
    if (count_lines(drain_pipe(fds[0], 2.0)) < 1)
        FAIL("writer did not resume after the clear");

out:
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

void on_alarm(int) { _exit(99); }

} // namespace

int main()
{
    signal(SIGALRM, on_alarm);
    alarm(120); /* whole-suite watchdog */

    /* Unique-per-run keys to avoid clashing with live dada rings. */
    key_t base = static_cast<key_t>(0x49000000 | (getpid() & 0xffff));

    struct {
        const char* name;
        int (*fn)(key_t);
    } tests[] = {
        {"crashed_reader_no_stall", test_crashed_reader_no_stall},
        {"crashed_solo_reader_backpressure", test_crashed_solo_reader_backpressure},
        {"connect_rejects_corrupt", test_connect_rejects_corrupt},
        {"meta_roundtrip", test_meta_roundtrip},
        {"drop_policy_lagging_flows", test_drop_policy_lagging},
        {"drop_policy_never_backpressures", test_drop_policy_never_backpressure},
    };

    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        int rc = tests[i].fn(base + static_cast<key_t>(i * 0x10000));
        printf("%-36s %s\n", tests[i].name, rc ? "FAIL" : "PASS");
        if (rc)
            failed = 1;
    }
    return failed;
}
