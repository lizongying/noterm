/* noterm PTY shim: minimal POSIX pseudo-terminal session management. */
#if !defined(__APPLE__)
#define _XOPEN_SOURCE 700
#endif

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#ifdef __APPLE__
#include <util.h>
#endif

/* openpty() lives in libutil on Linux; use the libc primitives there so the
 * project links without -lutil. macOS keeps its native openpty(). */
static int noterm_open_pty(int *master, int *slave, struct winsize *ws) {
#ifdef __APPLE__
    return openpty(master, slave, NULL, NULL, ws);
#else
    int m = posix_openpt(O_RDWR | O_NOCTTY);
    if (m < 0) return -1;
    if (grantpt(m) != 0 || unlockpt(m) != 0) {
        close(m);
        return -1;
    }
    const char *name = ptsname(m);
    if (name == NULL) {
        close(m);
        return -1;
    }
    int s = open(name, O_RDWR | O_NOCTTY);
    if (s < 0) {
        close(m);
        return -1;
    }
    if (ws != NULL) ioctl(s, TIOCSWINSZ, ws);
    *master = m;
    *slave = s;
    return 0;
#endif
}

/* ── raw terminal boundary ─────────────────────────────────────────── */

static struct termios noterm_saved_termios;
static int noterm_term_saved = 0;
static int noterm_term_fd = -1;

static void noterm_restore_terminal(void) {
    if (noterm_term_saved) {
        tcsetattr(noterm_term_fd, TCSAFLUSH, &noterm_saved_termios);
        noterm_term_saved = 0;
        noterm_term_fd = -1;
    }
}

int64_t noterm_tty_enter(int64_t fd) {
    if (noterm_term_saved && noterm_term_fd == (int)fd) return 0;
    if (noterm_term_saved) noterm_restore_terminal();
    if (tcgetattr((int)fd, &noterm_saved_termios) != 0) return -1;

    struct termios raw = noterm_saved_termios;
    raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    raw.c_oflag &= ~OPOST;
    raw.c_lflag &= ~(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    raw.c_cflag &= ~(CSIZE | PARENB);
    raw.c_cflag |= CS8;
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr((int)fd, TCSAFLUSH, &raw) != 0) return -1;

    noterm_term_fd = (int)fd;
    noterm_term_saved = 1;
    atexit(noterm_restore_terminal);
    return 0;
}

void noterm_tty_leave(int64_t fd) {
    if (noterm_term_saved && (fd < 0 || noterm_term_fd == (int)fd)) {
        noterm_restore_terminal();
    }
}

int64_t noterm_tty_size(int64_t fd) {
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    if (ioctl((int)fd, TIOCGWINSZ, &ws) != 0 || ws.ws_row == 0 || ws.ws_col == 0) {
        return (24 << 16) | 80;
    }
    return ((int64_t)ws.ws_row << 16) | ws.ws_col;
}

int64_t noterm_tty_poll(int64_t fd, int64_t timeout_ms) {
    struct pollfd pfd;
    pfd.fd = (int)fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, (int)timeout_ms);
    if (rc < 0) return errno == EINTR ? 0 : -1;
    if (rc > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) return 1;
    return 0;
}

int64_t noterm_tty_read(int64_t fd, char *out, int64_t cap) {
    if (cap <= 0) return 0;
    ssize_t n;
    do {
        n = read((int)fd, out, (size_t)cap);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? -1 : (int64_t)n;
}

int64_t noterm_tty_write(int64_t fd, const char *data, int64_t len) {
    if (data == NULL || len <= 0) return 0;
    int64_t total = 0;
    while (total < len) {
        ssize_t n = write((int)fd, data + total, (size_t)(len - total));
        if (n < 0) {
            if (errno == EINTR) continue;
            return total > 0 ? total : -1;
        }
        total += n;
    }
    return total;
}

/* Byte-buffer variant used by the renderer and the input path. */
int64_t noterm_tty_write_buf(int64_t fd, const char *data, int64_t len) {
    return noterm_tty_write(fd, data, len);
}

int64_t noterm_tty_isatty(int64_t fd) {
    return isatty((int)fd) == 1 ? 1 : 0;
}

/* ── PTY sessions ──────────────────────────────────────────────────── */

#define NOTERM_MAX_SESSIONS 16

typedef struct {
    int master;
    pid_t pid;
    int alive;
} noterm_session;

static noterm_session noterm_sessions[NOTERM_MAX_SESSIONS];
static int noterm_ready = 0;

static void noterm_init(void) {
    if (noterm_ready) return;
    for (int i = 0; i < NOTERM_MAX_SESSIONS; i++) {
        noterm_sessions[i].master = -1;
        noterm_sessions[i].pid = -1;
        noterm_sessions[i].alive = 0;
    }
    noterm_ready = 1;
}

static int noterm_valid(int64_t id) {
    noterm_init();
    return id >= 0 && id < NOTERM_MAX_SESSIONS && noterm_sessions[id].alive;
}

int64_t noterm_pty_new(const char *shell, int64_t rows, int64_t cols) {
    noterm_init();
    int slot = -1;
    for (int i = 0; i < NOTERM_MAX_SESSIONS; i++) {
        if (!noterm_sessions[i].alive && noterm_sessions[i].master < 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) return -1;

    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ws.ws_col = (unsigned short)(cols > 0 ? cols : 80);

    int master = -1;
    int slave = -1;
    if (noterm_open_pty(&master, &slave, &ws) != 0) return -1;

    pid_t pid = fork();
    if (pid == 0) {
        close(master);
        setsid();
#ifdef TIOCSCTTY
        ioctl(slave, TIOCSCTTY, 0);
#endif
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) close(slave);

        const char *sh = (shell != NULL && shell[0] != '\0') ? shell : "/bin/sh";
        const char *slash = strrchr(sh, '/');
        const char *argv0 = slash != NULL ? slash + 1 : sh;
        const char *term = getenv("NOTERM_TERM");
        setenv("TERM", (term != NULL && term[0] != '\0') ? term : "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        setenv("TERM_PROGRAM", "noterm", 1);
        setenv("NOTERM", "1", 1);
        execl(sh, argv0, "-l", (char *)NULL);
        execl(sh, argv0, (char *)NULL);
        _exit(127);
    }
    if (pid < 0) {
        close(master);
        close(slave);
        return -1;
    }

    close(slave);
    int flags = fcntl(master, F_GETFL, 0);
    if (flags >= 0) fcntl(master, F_SETFL, flags | O_NONBLOCK);

    noterm_sessions[slot].master = master;
    noterm_sessions[slot].pid = pid;
    noterm_sessions[slot].alive = 1;
    return (int64_t)slot;
}

int64_t noterm_pty_write(int64_t id, const char *data, int64_t len) {
    if (!noterm_valid(id) || data == NULL || len <= 0) return -1;
    ssize_t n = write(noterm_sessions[id].master, data, (size_t)len);
    return n < 0 ? -1 : (int64_t)n;
}

int64_t noterm_pty_write_buf(int64_t id, const char *data, int64_t len) {
    return noterm_pty_write(id, data, len);
}

int64_t noterm_pty_read(int64_t id, char *out, int64_t cap) {
    if (!noterm_valid(id) || out == NULL || cap <= 0) return -1;
    int fd = noterm_sessions[id].master;

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int rc = poll(&pfd, 1, 0);
    if (rc <= 0) return -1;

    ssize_t n = read(fd, out, (size_t)cap);
    if (n > 0) return (int64_t)n;
    if (n == 0 || errno == EIO) {
        close(fd);
        noterm_sessions[id].master = -1;
        noterm_sessions[id].alive = 0;
        return 0;
    }
    return -1;
}

int64_t noterm_pty_size(int64_t id, int64_t rows, int64_t cols) {
    if (!noterm_valid(id)) return -1;
    struct winsize ws;
    memset(&ws, 0, sizeof(ws));
    ws.ws_row = (unsigned short)(rows > 0 ? rows : 24);
    ws.ws_col = (unsigned short)(cols > 0 ? cols : 80);
    int rc = ioctl(noterm_sessions[id].master, TIOCSWINSZ, &ws);
    if (noterm_sessions[id].pid > 0) {
        killpg(noterm_sessions[id].pid, SIGWINCH);
    }
    return rc == 0 ? 1 : -1;
}

int64_t noterm_pty_alive(int64_t id) {
    noterm_init();
    if (id < 0 || id >= NOTERM_MAX_SESSIONS) return 0;
    noterm_session *s = &noterm_sessions[id];
    if (!s->alive) return 0;

    if (s->pid > 0) {
        int status = 0;
        pid_t rc = waitpid(s->pid, &status, WNOHANG);
        if (rc == s->pid) {
            s->pid = -1;
            s->alive = 0;
            if (s->master >= 0) {
                close(s->master);
                s->master = -1;
            }
            return 0;
        }
    }
    return 1;
}

/* Reap a child without ever blocking indefinitely. On macOS a login shell can
 * survive SIGHUP/SIGTERM and leave a blocking waitpid() stuck even after the
 * process group has been SIGKILLed, which used to hang `quit` in headless
 * mode. A bounded WNOHANG loop keeps shutdown deterministic.
 * Use poll() for the delay: glibc hides usleep() under _XOPEN_SOURCE 700,
 * which made the Linux CI build fail with an implicit-declaration error. */
static int noterm_reap_timeout(pid_t pid, int rounds) {
    int status = 0;
    for (int i = 0; i < rounds; i++) {
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid || rc == -1) return 1;
        poll(NULL, 0, 20); /* 20ms, same as usleep(20000) */
    }
    return 0;
}

int64_t noterm_pty_close(int64_t id) {
    noterm_init();
    if (id < 0 || id >= NOTERM_MAX_SESSIONS) return -1;
    noterm_session *s = &noterm_sessions[id];

    if (s->pid > 0) {
        killpg(s->pid, SIGHUP);
        kill(s->pid, SIGHUP);
        killpg(s->pid, SIGTERM);
        kill(s->pid, SIGTERM);
        if (!noterm_reap_timeout(s->pid, 50)) {
            killpg(s->pid, SIGKILL);
            kill(s->pid, SIGKILL);
            noterm_reap_timeout(s->pid, 50);
        }
    }
    if (s->master >= 0) close(s->master);
    s->master = -1;
    s->pid = -1;
    s->alive = 0;
    return 1;
}

/* ── signals ───────────────────────────────────────────────────────── */

static volatile sig_atomic_t noterm_sig_quit = 0;

static void noterm_on_signal(int sig) {
    (void)sig;
    noterm_sig_quit = 1;
}

void noterm_signals_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = noterm_on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

int64_t noterm_signal_quit(void) {
    return noterm_sig_quit ? 1 : 0;
}
