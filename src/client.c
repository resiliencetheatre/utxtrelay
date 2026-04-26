#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif

#ifndef _XOPEN_SOURCE_EXTENDED
#define _XOPEN_SOURCE_EXTENDED 1
#endif

#include "protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <stdarg.h>
#include <locale.h>
#include <limits.h>

#ifdef HAVE_NCURSES
#include <wchar.h>
#if defined(__has_include)
#  if __has_include(<ncursesw/curses.h>)
#    include <ncursesw/curses.h>
#  else
#    include <curses.h>
#  endif
#else
#  include <curses.h>
#endif
#endif

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "Usage: %s -s server [-p port] -n name -r room [-i heartbeat] [-C]\n"
        "  -s host       server hostname or IP\n"
        "  -p port       UDP port, default %s\n"
        "  -n name       local nickname, max %d bytes\n"
        "  -r room       room name, max %d bytes\n"
        "  -i seconds    heartbeat interval, default %d\n"
        "  -C            ncurses full-screen UI, if built with ncurses\n"
        "  --curses      same as -C\n"
        "\n"
        "Interactive commands:\n"
        "  text              send room message\n"
        "  /msg NAME text    send direct message\n"
        "  /who              ask server for visible names in room\n"
        "  /quit             exit\n",
        argv0, UTXT_DEFAULT_PORT, UTXT_MAX_NAME, UTXT_MAX_ROOM, UTXT_DEFAULT_HEARTBEAT_SEC);
}

static int connect_udp(const char *host, const char *port) {
    struct addrinfo hints, *res = NULL, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;

    int rc = getaddrinfo(host, port, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(rc));
        return -1;
    }

    int fd = -1;
    for (rp = res; rp; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static int send_packet(int fd, uint8_t type, uint32_t *seq, uint64_t session,
                       const char *room, const char *name, const char *target, const char *body) {
    struct utxt_packet pkt;
    utxt_packet_init(&pkt, type, (*seq)++, session, room, name, target ? target : "", body ? body : "");
    uint8_t buf[UTXT_MAX_PACKET];
    size_t len = 0;
    if (utxt_build_packet(buf, sizeof(buf), &pkt, &len) != 0) return -1;
    ssize_t n = send(fd, buf, len, 0);
    return n == (ssize_t)len ? 0 : -1;
}

static void trim_newline(char *s) {
    size_t n = strlen(s);
    while (n && (s[n - 1] == '\n' || s[n - 1] == '\r')) s[--n] = '\0';
}

static int parse_command_and_send(int fd, uint32_t *seq, uint64_t session,
                                  const char *room, const char *name,
                                  const char *line, char *errmsg, size_t errmsg_len) {
    if (errmsg && errmsg_len) errmsg[0] = '\0';
    if (!line || line[0] == '\0') return 0;

    if (strcmp(line, "/quit") == 0) {
        send_packet(fd, UTXT_PKT_BYE, seq, session, room, name, "", "");
        g_stop = 1;
        return 0;
    }
    if (strcmp(line, "/who") == 0) {
        if (send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "") != 0) {
            if (errmsg) snprintf(errmsg, errmsg_len, "send /who failed: %s", strerror(errno));
            return -1;
        }
        return 0;
    }
    if (strncmp(line, "/msg ", 5) == 0) {
        char tmp[UTXT_MAX_BODY + 128];
        snprintf(tmp, sizeof(tmp), "%s", line);
        char *target = tmp + 5;
        while (*target == ' ') target++;
        char *body = strchr(target, ' ');
        if (!body) {
            if (errmsg) snprintf(errmsg, errmsg_len, "usage: /msg NAME text");
            return -1;
        }
        *body++ = '\0';
        while (*body == ' ') body++;
        if (!*target || !*body) {
            if (errmsg) snprintf(errmsg, errmsg_len, "usage: /msg NAME text");
            return -1;
        }
        if (send_packet(fd, UTXT_PKT_DIRECT_MSG, seq, session, room, name, target, body) != 0) {
            if (errmsg) snprintf(errmsg, errmsg_len, "send direct failed: %s", strerror(errno));
            return -1;
        }
        return 1;
    }

    if (send_packet(fd, UTXT_PKT_ROOM_MSG, seq, session, room, name, "", line) != 0) {
        if (errmsg) snprintf(errmsg, errmsg_len, "send room failed: %s", strerror(errno));
        return -1;
    }
    return 2;
}

static int recv_packet(int fd, struct utxt_packet *pkt, char *err, size_t errlen) {
    uint8_t buf[UTXT_MAX_PACKET];
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    if (n <= 0) return -1;
    return utxt_parse_packet(buf, (size_t)n, pkt, err, errlen);
}

static void plain_handle_rx(int fd) {
    struct utxt_packet pkt;
    char err[128];
    if (recv_packet(fd, &pkt, err, sizeof(err)) != 0) {
        fprintf(stderr, "received invalid packet: %s\n", err);
        return;
    }

    switch (pkt.type) {
    case UTXT_PKT_ROOM_MSG:
        printf("[%s] %s: %s\n", pkt.room, pkt.name, pkt.body);
        break;
    case UTXT_PKT_DIRECT_MSG:
        printf("[dm] %s: %s\n", pkt.name, pkt.body);
        break;
    case UTXT_PKT_WHO_REPLY:
        printf("[who %s] %s\n", pkt.room, pkt.body_len ? pkt.body : "no peers visible");
        break;
    case UTXT_PKT_ERROR:
        fprintf(stderr, "[server error] %s\n", pkt.body);
        break;
    default:
        printf("[packet type %u] %s: %s\n", pkt.type, pkt.name, pkt.body);
        break;
    }
    fflush(stdout);
}

static void plain_handle_stdin(int fd, uint32_t *seq, uint64_t session, const char *room, const char *name) {
    char line[UTXT_MAX_BODY + 128];
    if (!fgets(line, sizeof(line), stdin)) {
        g_stop = 1;
        return;
    }
    trim_newline(line);
    char errmsg[128];
    int rc = parse_command_and_send(fd, seq, session, room, name, line, errmsg, sizeof(errmsg));
    if (rc < 0) fprintf(stderr, "%s\n", errmsg[0] ? errmsg : "command failed");
}

static int run_plain_client(int fd, uint32_t *seq, uint64_t session,
                            const char *host, const char *port,
                            const char *room, const char *name, int heartbeat) {
    fprintf(stderr, "connected to %s:%s as %s in room %s, session=%016llx\n",
            host, port, name, room, (unsigned long long)session);
    fprintf(stderr, "type text, /msg NAME text, /who, or /quit\n");

    struct pollfd pfds[2];
    pfds[0].fd = fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = STDIN_FILENO;
    pfds[1].events = POLLIN;

    time_t next_hb = time(NULL) + heartbeat;
    while (!g_stop) {
        time_t now = time(NULL);
        int timeout_ms = (int)((next_hb > now ? next_hb - now : 0) * 1000);
        int pr = poll(pfds, 2, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            return 1;
        }
        now = time(NULL);
        if (now >= next_hb) {
            if (send_packet(fd, UTXT_PKT_HEARTBEAT, seq, session, room, name, "", "") != 0) perror("send heartbeat");
            next_hb = now + heartbeat;
        }
        if (pr == 0) continue;
        if (pfds[0].revents & POLLIN) plain_handle_rx(fd);
        if (pfds[1].revents & POLLIN) plain_handle_stdin(fd, seq, session, room, name);
    }
    return 0;
}

#ifdef HAVE_NCURSES
#define CHAT_HISTORY 512
#define CHAT_TEXT_MAX 1024
#define USERS_MAX 256
#define USER_NAME_MAX 48
#define INPUT_MAX UTXT_MAX_BODY
#define WHO_INTERVAL_SEC 30

struct chat_line {
    time_t ts;
    int is_system;
    int is_direct;
    char text[CHAT_TEXT_MAX];
};

struct tui_state {
    WINDOW *chat_win;
    WINDOW *users_win;
    WINDOW *input_win;
    int rows, cols;
    int chat_h, chat_w, users_w, input_h;
    int color;
    struct chat_line chat[CHAT_HISTORY];
    int chat_start;
    int chat_count;
    char users[USERS_MAX][USER_NAME_MAX];
    int user_count;
    wchar_t input_w[INPUT_MAX + 1];
    size_t input_len;      /* number of wide characters */
    size_t cursor_pos;     /* cursor position in wide characters */
    const char *room;
    const char *name;
};

static void tui_add_line(struct tui_state *t, int is_system, int is_direct, const char *fmt, ...) {
    int idx;
    if (t->chat_count < CHAT_HISTORY) {
        idx = (t->chat_start + t->chat_count) % CHAT_HISTORY;
        t->chat_count++;
    } else {
        idx = t->chat_start;
        t->chat_start = (t->chat_start + 1) % CHAT_HISTORY;
    }
    t->chat[idx].ts = time(NULL);
    t->chat[idx].is_system = is_system;
    t->chat[idx].is_direct = is_direct;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t->chat[idx].text, sizeof(t->chat[idx].text), fmt, ap);
    va_end(ap);
}

static void tui_destroy_windows(struct tui_state *t) {
    if (t->chat_win) { delwin(t->chat_win); t->chat_win = NULL; }
    if (t->users_win) { delwin(t->users_win); t->users_win = NULL; }
    if (t->input_win) { delwin(t->input_win); t->input_win = NULL; }
}

static int tui_layout(struct tui_state *t) {
    getmaxyx(stdscr, t->rows, t->cols);
    if (t->rows < 12 || t->cols < 50) return -1;

    tui_destroy_windows(t);
    t->input_h = 3;
    t->users_w = t->cols >= 90 ? 26 : 20;
    if (t->users_w > t->cols / 2) t->users_w = t->cols / 3;
    t->chat_h = t->rows - t->input_h;
    t->chat_w = t->cols - t->users_w;

    t->chat_win = newwin(t->chat_h, t->chat_w, 0, 0);
    t->users_win = newwin(t->chat_h, t->users_w, 0, t->chat_w);
    t->input_win = newwin(t->input_h, t->cols, t->chat_h, 0);
    if (!t->chat_win || !t->users_win || !t->input_win) return -1;

    scrollok(t->chat_win, FALSE);
    keypad(stdscr, TRUE);
    keypad(t->input_win, TRUE);
    return 0;
}

static void tui_draw_chat(struct tui_state *t) {
    werase(t->chat_win);
    box(t->chat_win, 0, 0);
    mvwprintw(t->chat_win, 0, 2, " room: %s ", t->room);

    int inner_h = t->chat_h - 2;
    int first = 0;
    if (t->chat_count > inner_h) first = t->chat_count - inner_h;

    for (int row = 0; row < inner_h && first + row < t->chat_count; row++) {
        int idx = (t->chat_start + first + row) % CHAT_HISTORY;
        char ts[16];
        struct tm tmv;
        localtime_r(&t->chat[idx].ts, &tmv);
        strftime(ts, sizeof(ts), "%H:%M", &tmv);

        if (t->color) {
            if (t->chat[idx].is_system) wattron(t->chat_win, COLOR_PAIR(2));
            else if (t->chat[idx].is_direct) wattron(t->chat_win, COLOR_PAIR(3));
        }
        mvwprintw(t->chat_win, row + 1, 1, "[%s] %.*s", ts, t->chat_w - 10, t->chat[idx].text);
        if (t->color) {
            if (t->chat[idx].is_system) wattroff(t->chat_win, COLOR_PAIR(2));
            else if (t->chat[idx].is_direct) wattroff(t->chat_win, COLOR_PAIR(3));
        }
    }
    wnoutrefresh(t->chat_win);
}

static void tui_draw_users(struct tui_state *t) {
    werase(t->users_win);
    box(t->users_win, 0, 0);
    mvwprintw(t->users_win, 0, 2, " participants ");
    int max_rows = t->chat_h - 2;
    for (int i = 0; i < t->user_count && i < max_rows; i++) {
        if (strcmp(t->users[i], t->name) == 0) {
            if (t->color) wattron(t->users_win, COLOR_PAIR(4));
            mvwprintw(t->users_win, i + 1, 1, "%.*s (you)", t->users_w - 8, t->users[i]);
            if (t->color) wattroff(t->users_win, COLOR_PAIR(4));
        } else {
            mvwprintw(t->users_win, i + 1, 1, "%.*s", t->users_w - 3, t->users[i]);
        }
    }
    if (t->user_count > max_rows) mvwprintw(t->users_win, t->chat_h - 1, 2, "+%d more", t->user_count - max_rows);
    wnoutrefresh(t->users_win);
}

static void tui_draw_input(struct tui_state *t) {
    werase(t->input_win);
    box(t->input_win, 0, 0);
    mvwprintw(t->input_win, 0, 2, " message ");

    int avail = t->cols - 5;
    if (avail < 1) avail = 1;

    /* The editable line is stored as wchar_t, not UTF-8 bytes. */
    size_t start = 0;
    if ((int)t->cursor_pos >= avail) start = t->cursor_pos - (size_t)avail + 1;

    wchar_t visible[INPUT_MAX + 1];
    size_t vis_len = 0;
    while (start + vis_len < t->input_len && (int)vis_len < avail) {
        visible[vis_len] = t->input_w[start + vis_len];
        vis_len++;
    }
    visible[vis_len] = L'\0';

    mvwaddstr(t->input_win, 1, 1, "> ");
    waddwstr(t->input_win, visible);
    wmove(t->input_win, 1, 3 + (int)(t->cursor_pos - start));
    wnoutrefresh(t->input_win);
}

static void tui_redraw(struct tui_state *t) {
    erase();
    if (tui_layout(t) != 0) {
        erase();
        mvprintw(0, 0, "Terminal too small: need at least 50x12");
        refresh();
        return;
    }
    tui_draw_chat(t);
    tui_draw_users(t);
    tui_draw_input(t);
    doupdate();
}

static void tui_update_users_from_body(struct tui_state *t, const char *body) {
    t->user_count = 0;
    char tmp[UTXT_MAX_BODY + 1];
    snprintf(tmp, sizeof(tmp), "%s", body ? body : "");
    char *save = NULL;
    for (char *tok = strtok_r(tmp, " \t\r\n", &save); tok && t->user_count < USERS_MAX; tok = strtok_r(NULL, " \t\r\n", &save)) {
        snprintf(t->users[t->user_count], sizeof(t->users[t->user_count]), "%s", tok);
        t->user_count++;
    }
}

static void tui_handle_rx(struct tui_state *t, int fd) {
    struct utxt_packet pkt;
    char err[128];
    if (recv_packet(fd, &pkt, err, sizeof(err)) != 0) {
        tui_add_line(t, 1, 0, "* invalid packet: %s", err);
        return;
    }

    switch (pkt.type) {
    case UTXT_PKT_ROOM_MSG:
        tui_add_line(t, 0, 0, "%s: %s", pkt.name, pkt.body);
        break;
    case UTXT_PKT_DIRECT_MSG:
        tui_add_line(t, 0, 1, "[dm] %s: %s", pkt.name, pkt.body);
        break;
    case UTXT_PKT_WHO_REPLY:
        tui_update_users_from_body(t, pkt.body);
        break;
    case UTXT_PKT_ERROR:
        tui_add_line(t, 1, 0, "* server error: %s", pkt.body);
        break;
    default:
        tui_add_line(t, 1, 0, "* packet type %u from %s", pkt.type, pkt.name);
        break;
    }
}

static int tui_input_to_utf8(struct tui_state *t, char *out, size_t outsz) {
    if (!out || outsz == 0) return -1;
    out[0] = '\0';

    mbstate_t st;
    memset(&st, 0, sizeof(st));
    size_t pos = 0;

    for (size_t i = 0; i < t->input_len; i++) {
        char mb[MB_LEN_MAX];
        size_t n = wcrtomb(mb, t->input_w[i], &st);
        if (n == (size_t)-1 || n == 0 || n > sizeof(mb)) return -1;
        if (pos + n >= outsz) return -2;
        memcpy(out + pos, mb, n);
        pos += n;
    }
    out[pos] = '\0';
    return 0;
}

static void tui_clear_input(struct tui_state *t) {
    t->input_w[0] = L'\0';
    t->input_len = 0;
    t->cursor_pos = 0;
}

static void tui_insert_wchar(struct tui_state *t, wint_t wch) {
    if (wch < 32 && wch != L'\t') return;
    if (t->input_len >= INPUT_MAX) return;

    memmove(t->input_w + t->cursor_pos + 1,
            t->input_w + t->cursor_pos,
            (t->input_len - t->cursor_pos + 1) * sizeof(t->input_w[0]));
    t->input_w[t->cursor_pos] = (wchar_t)wch;
    t->input_len++;
    t->cursor_pos++;
}

static void tui_backspace(struct tui_state *t) {
    if (t->cursor_pos == 0) return;
    memmove(t->input_w + t->cursor_pos - 1,
            t->input_w + t->cursor_pos,
            (t->input_len - t->cursor_pos + 1) * sizeof(t->input_w[0]));
    t->cursor_pos--;
    t->input_len--;
}

static void tui_delete(struct tui_state *t) {
    if (t->cursor_pos >= t->input_len) return;
    memmove(t->input_w + t->cursor_pos,
            t->input_w + t->cursor_pos + 1,
            (t->input_len - t->cursor_pos) * sizeof(t->input_w[0]));
    t->input_len--;
}

static void tui_submit(struct tui_state *t, int fd, uint32_t *seq, uint64_t session) {
    if (t->input_len == 0) return;

    char line[INPUT_MAX + 1];
    int conv = tui_input_to_utf8(t, line, sizeof(line));
    if (conv == -2) {
        tui_add_line(t, 1, 0, "* message is too long after UTF-8 encoding; shorten it");
        return;
    }
    if (conv != 0) {
        tui_add_line(t, 1, 0, "* could not convert input to UTF-8/local encoding");
        return;
    }

    tui_clear_input(t);

    char errmsg[160];
    int rc = parse_command_and_send(fd, seq, session, t->room, t->name, line, errmsg, sizeof(errmsg));
    if (rc < 0) {
        tui_add_line(t, 1, 0, "* %s", errmsg[0] ? errmsg : "command failed");
    } else if (rc == 1) {
        const char *target = line + 5;
        while (*target == ' ') target++;
        const char *body = strchr(target, ' ');
        if (body) {
            char target_copy[UTXT_MAX_TARGET + 1];
            size_t n = (size_t)(body - target);
            if (n > UTXT_MAX_TARGET) n = UTXT_MAX_TARGET;
            memcpy(target_copy, target, n);
            target_copy[n] = '\0';
            while (*body == ' ') body++;
            tui_add_line(t, 0, 1, "[dm -> %s] %s: %s", target_copy, t->name, body);
        }
    } else if (rc == 2) {
        tui_add_line(t, 0, 0, "%s: %s", t->name, line);
    }
}

static void tui_handle_wch(struct tui_state *t, wint_t wch, int is_keycode,
                           int fd, uint32_t *seq, uint64_t session) {
    if (is_keycode) {
        switch ((int)wch) {
        case KEY_ENTER:
            tui_submit(t, fd, seq, session);
            break;
        case KEY_LEFT:
            if (t->cursor_pos > 0) t->cursor_pos--;
            break;
        case KEY_RIGHT:
            if (t->cursor_pos < t->input_len) t->cursor_pos++;
            break;
        case KEY_HOME:
            t->cursor_pos = 0;
            break;
        case KEY_END:
            t->cursor_pos = t->input_len;
            break;
        case KEY_BACKSPACE:
            tui_backspace(t);
            break;
        case KEY_DC:
            tui_delete(t);
            break;
        case KEY_RESIZE:
            tui_redraw(t);
            break;
        case KEY_F(5):
            if (send_packet(fd, UTXT_PKT_WHO, seq, session, t->room, t->name, "", "") != 0)
                tui_add_line(t, 1, 0, "* send /who failed: %s", strerror(errno));
            break;
        default:
            break;
        }
        return;
    }

    switch (wch) {
    case L'\n':
    case L'\r':
        tui_submit(t, fd, seq, session);
        break;
    case 27: /* Esc */
        g_stop = 1;
        break;
    case 1: /* Ctrl-A */
        t->cursor_pos = 0;
        break;
    case 5: /* Ctrl-E */
        t->cursor_pos = t->input_len;
        break;
    case 8:
    case 127:
        tui_backspace(t);
        break;
    case 21: /* Ctrl-U */
        tui_clear_input(t);
        break;
    default:
        tui_insert_wchar(t, wch);
        break;
    }
}

static int run_curses_client(int fd, uint32_t *seq, uint64_t session,
                             const char *host, const char *port,
                             const char *room, const char *name, int heartbeat) {
    (void)host;
    (void)port;
    setlocale(LC_ALL, "");
    struct tui_state t;
    memset(&t, 0, sizeof(t));
    t.room = room;
    t.name = name;

    initscr();
    cbreak();
    noecho();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(1);

    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(2, COLOR_CYAN, -1);   /* system */
        init_pair(3, COLOR_YELLOW, -1); /* direct */
        init_pair(4, COLOR_GREEN, -1);  /* self */
        t.color = 1;
    }

    snprintf(t.users[0], sizeof(t.users[0]), "%s", name);
    t.user_count = 1;
    tui_add_line(&t, 1, 0, "* connected as %s in room %s", name, room);
    tui_add_line(&t, 1, 0, "* commands: /msg NAME text, /who, /quit. F5 refreshes users. Esc exits.");
    tui_redraw(&t);

    send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "");
    time_t now = time(NULL);
    time_t next_hb = now + heartbeat;
    time_t next_who = now + WHO_INTERVAL_SEC;

    while (!g_stop) {
        now = time(NULL);
        int next_sec = heartbeat;
        if (next_hb <= now || next_who <= now) next_sec = 0;
        else {
            time_t min_next = next_hb < next_who ? next_hb : next_who;
            next_sec = (int)(min_next - now);
        }
        int timeout_ms = next_sec > 0 ? next_sec * 1000 : 100;
        if (timeout_ms > 250) timeout_ms = 250;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            tui_add_line(&t, 1, 0, "* poll failed: %s", strerror(errno));
            break;
        }
        if (pr > 0 && (pfd.revents & POLLIN)) tui_handle_rx(&t, fd);

        wint_t wch;
        int gr;
        while ((gr = get_wch(&wch)) != ERR) {
            tui_handle_wch(&t, wch, gr == KEY_CODE_YES, fd, seq, session);
        }

        now = time(NULL);
        if (now >= next_hb) {
            if (send_packet(fd, UTXT_PKT_HEARTBEAT, seq, session, room, name, "", "") != 0)
                tui_add_line(&t, 1, 0, "* heartbeat failed: %s", strerror(errno));
            next_hb = now + heartbeat;
        }
        if (now >= next_who) {
            if (send_packet(fd, UTXT_PKT_WHO, seq, session, room, name, "", "") != 0)
                tui_add_line(&t, 1, 0, "* who refresh failed: %s", strerror(errno));
            next_who = now + WHO_INTERVAL_SEC;
        }

        tui_draw_chat(&t);
        tui_draw_users(&t);
        tui_draw_input(&t);
        doupdate();
    }

    send_packet(fd, UTXT_PKT_BYE, seq, session, room, name, "", "");
    tui_destroy_windows(&t);
    endwin();
    return 0;
}
#else
static int run_curses_client(int fd, uint32_t *seq, uint64_t session,
                             const char *host, const char *port,
                             const char *room, const char *name, int heartbeat) {
    (void)fd; (void)seq; (void)session; (void)host; (void)port; (void)room; (void)name; (void)heartbeat;
    fprintf(stderr, "This binary was built without ncurses support. Rebuild with: make WITH_CURSES=1\n");
    return 1;
}
#endif

int main(int argc, char **argv) {
    const char *host = NULL;
    const char *port = UTXT_DEFAULT_PORT;
    const char *name = NULL;
    const char *room = NULL;
    int heartbeat = UTXT_DEFAULT_HEARTBEAT_SEC;
    int use_curses = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--curses") == 0 || strcmp(argv[i], "-C") == 0) {
            use_curses = 1;
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            host = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            port = argv[++i];
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) {
            room = argv[++i];
        } else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            heartbeat = atoi(argv[++i]);
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }

    if (!host || !name || !room || heartbeat <= 0 || strlen(name) > UTXT_MAX_NAME || strlen(room) > UTXT_MAX_ROOM) {
        usage(argv[0]);
        return 1;
    }

    int fd = connect_udp(host, port);
    if (fd < 0) { perror("connect_udp"); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    uint64_t session = utxt_random_u64();
    uint32_t seq = 1;

    if (send_packet(fd, UTXT_PKT_HELLO, &seq, session, room, name, "", "") != 0) {
        perror("send hello");
        close(fd);
        return 1;
    }

    int rc;
    if (use_curses)
        rc = run_curses_client(fd, &seq, session, host, port, room, name, heartbeat);
    else
        rc = run_plain_client(fd, &seq, session, host, port, room, name, heartbeat);

    close(fd);
    return rc;
}
