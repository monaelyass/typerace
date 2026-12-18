/*
 * client.c - TypeRace client.
 *
 * Usage: ./client <host> <port> <name> [bot-wpm]
 *   ./client localhost 52000 noor        play from the keyboard
 *   ./client localhost 52000 bot1 45     a bot that types at ~45 wpm
 *
 * The client watches two things at once with select(): the keyboard and
 * the server socket. That way other players' progress bars keep moving
 * while you type. During a race the terminal is put in non-canonical
 * mode (termios) so each keystroke arrives immediately, without Enter.
 *
 * Note: this file was written with the help of Claude (Anthropic,
 * claude.ai) and then reviewed, tested and edited by our group.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

#include "netutil.h"
#include "protocol.h"

/* ANSI escape codes for colour and clearing the screen. */
#define CLEAR  "\033[H\033[2J"
#define GREEN  "\033[32m"
#define RED    "\033[31m"
#define BOLD   "\033[1m"
#define UNDER  "\033[4m"
#define RESET  "\033[0m"
#define BAR_WIDTH 30

/* ---- state ------------------------------------------------------------- */

enum ClientState { C_LOBBY, C_COUNTDOWN, C_RACING, C_FINISHED };

struct Named {
    uint32_t id;
    uint32_t value;                 /* ready flag, or percent done */
    char name[NAME_FIELD_LEN];
};

static int sock = -1;
static uint32_t my_id = 0;
static enum ClientState state = C_LOBBY;
static int am_ready = 0;

static struct Named lobby[MAX_PLAYERS];
static int nlobby = 0;
static struct Named progress[MAX_PLAYERS];
static int nprogress = 0;
static struct ResultEntry results[MAX_PLAYERS];
static int nresults = 0;
static uint32_t countdown = 0;

static char sentence[MAX_SENTENCE_LEN + 1];
static uint32_t slen = 0, pos = 0, typos = 0;
static char last_error[128] = "";

static int bot_wpm = 0;             /* 0 = human player */
static long bot_next_key_ms = 0;

static struct termios saved_tty;
static int tty_saved = 0;

/* ---- terminal ---------------------------------------------------------- */

static void restore_tty(void) {
    if (tty_saved) {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_tty);
    }
}

/* Ctrl-C: put the terminal back the way it was before we quit. */
static void on_signal(int sig) {
    (void)sig;
    restore_tty();                  /* tcsetattr is async-signal-safe */
    _exit(130);
}

/* Keys arrive one at a time and are not echoed. Ctrl-C still works. */
static void enter_raw_mode(void) {
    if (!isatty(STDIN_FILENO) || tcgetattr(STDIN_FILENO, &saved_tty) < 0) {
        return;                     /* not a terminal: nothing to do */
    }
    tty_saved = 1;
    atexit(restore_tty);
    struct termios raw = saved_tty;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSANOW, &raw) < 0) {
        perror("tcsetattr");
    }
}

static long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000L + tv.tv_usec / 1000;
}

/* ---- drawing ----------------------------------------------------------- */

static const char *name_of(uint32_t id) {
    for (int i = 0; i < nlobby; i++) {
        if (lobby[i].id == id) {
            return lobby[i].name;
        }
    }
    return "(left)";
}

static void draw_bar(const char *name, uint32_t percent, int me) {
    int filled = (int)(percent * BAR_WIDTH / 100);
    printf("  %s%-15s%s [", me ? BOLD : "", name, me ? RESET : "");
    for (int i = 0; i < BAR_WIDTH; i++) {
        printf("%s", i < filled ? "#" : ".");
    }
    printf("] %3u%%\n", percent);
}

static void redraw(void) {
    printf(CLEAR BOLD "=== TypeRace ===" RESET "\n\n");
    if (state == C_LOBBY) {
        printf("Lobby (%d joined, %d needed to start):\n", nlobby,
               MIN_PLAYERS);
        for (int i = 0; i < nlobby; i++) {
            printf("  %-15s %s%s\n", lobby[i].name,
                   lobby[i].value ? GREEN "READY" RESET : "",
                   lobby[i].id == my_id ? "  (you)" : "");
        }
        if (nresults > 0) {
            printf("\nLast race:\n");
            /* finishers in order of place, then everyone who did not */
            for (uint32_t place = 1; place <= (uint32_t)nresults; place++) {
                for (int i = 0; i < nresults; i++) {
                    struct ResultEntry *r = &results[i];
                    if (r->place == place) {
                        printf("  #%u %-15s %3u wpm  %3u%% accuracy\n",
                               r->place, r->name, r->wpm, r->accuracy);
                    }
                }
            }
            for (int i = 0; i < nresults; i++) {
                if (results[i].place == 0) {
                    printf("  DNF %-15s\n", results[i].name);
                }
            }
        }
        printf("\n%s\n", am_ready ? "Waiting for others..."
                                  : "Press r when ready, q to quit.");
    } else if (state == C_COUNTDOWN) {
        printf("\n        " BOLD "%u" RESET "\n\n", countdown);
    } else {
        /* sentence: typed part green, next char underlined */
        printf("  " GREEN "%.*s" RESET, (int)pos, sentence);
        if (pos < slen) {
            printf(UNDER "%c" RESET "%s", sentence[pos], sentence + pos + 1);
        }
        printf("\n\n");
        for (int i = 0; i < nprogress; i++) {
            draw_bar(name_of(progress[i].id), progress[i].value,
                     progress[i].id == my_id);
        }
        printf("\n  typos: %u%s\n", typos,
               state == C_FINISHED ? "   Finished! Waiting for others..."
                                   : "");
    }
    if (last_error[0]) {
        printf("\n" RED "%s" RESET "\n", last_error);
    }
    fflush(stdout);
}

/* ---- sending ----------------------------------------------------------- */

static void send_or_die(uint32_t type, const void *payload, uint32_t len) {
    if (send_msg(sock, type, payload, len) < 0) {
        restore_tty();
        perror("lost connection to server");
        exit(1);
    }
}

static void send_ready(void) {
    if (!am_ready) {
        am_ready = 1;
        send_or_die(MSG_READY, NULL, 0);
    }
}

/* One key typed during a race. Only the correct next character moves
 * the cursor forward; anything else counts as a typo. */
static void type_char(char c) {
    if (state != C_RACING) {
        return;
    }
    if (c != sentence[pos]) {
        typos++;
        return;
    }
    pos++;
    uint32_t n = htonl(pos);
    send_or_die(MSG_PROGRESS, &n, sizeof(n));
    if (pos == slen) {
        char buf[MAX_PAYLOAD];
        uint32_t nt = htonl(typos);
        memcpy(buf, &nt, sizeof(nt));
        memcpy(buf + sizeof(nt), sentence, slen);
        send_or_die(MSG_FINISH, buf, (uint32_t)(sizeof(nt) + slen));
        state = C_FINISHED;
    }
}

/* ---- receiving --------------------------------------------------------- */

/* Read a "uint32 count, then count fixed-size entries" payload.
 * Returns the count, or -1 if the length does not add up. */
static int read_count(const char *payload, uint32_t len, size_t entry) {
    uint32_t count;
    if (len < sizeof(count)) {
        return -1;
    }
    memcpy(&count, payload, sizeof(count));
    count = ntohl(count);
    if (count > MAX_PLAYERS || len != sizeof(count) + count * entry) {
        return -1;
    }
    return (int)count;
}

static void handle_server_msg(uint32_t type, const char *payload,
                              uint32_t len) {
    const char *body = payload + sizeof(uint32_t);
    int n;
    switch (type) {
    case MSG_WELCOME:
        if (len != sizeof(uint32_t)) {
            goto malformed;
        }
        memcpy(&my_id, payload, sizeof(my_id));
        my_id = ntohl(my_id);
        if (bot_wpm) {
            send_ready();
        }
        break;

    case MSG_LOBBY_UPDATE:
        if ((n = read_count(payload, len, sizeof(struct LobbyEntry))) < 0) {
            goto malformed;
        }
        nlobby = n;
        for (int i = 0; i < n; i++) {
            struct LobbyEntry e;
            memcpy(&e, body + i * sizeof(e), sizeof(e));
            lobby[i].id = ntohl(e.player_id);
            lobby[i].value = ntohl(e.ready);
            memcpy(lobby[i].name, e.name, NAME_FIELD_LEN);
            lobby[i].name[NAME_FIELD_LEN - 1] = '\0';
        }
        break;

    case MSG_COUNTDOWN:
        if (len != sizeof(uint32_t)) {
            goto malformed;
        }
        memcpy(&countdown, payload, sizeof(countdown));
        countdown = ntohl(countdown);
        if (am_ready) {
            state = C_COUNTDOWN;
        }
        break;

    case MSG_RACE_START:
        if (len <= sizeof(uint32_t) ||
            len - sizeof(uint32_t) > MAX_SENTENCE_LEN) {
            goto malformed;
        }
        slen = len - (uint32_t)sizeof(uint32_t);
        memcpy(sentence, body, slen);
        sentence[slen] = '\0';
        pos = typos = 0;
        nprogress = 0;
        state = C_RACING;
        last_error[0] = '\0';
        bot_next_key_ms = now_ms();
        break;

    case MSG_PROGRESS_UPDATE:
        if ((n = read_count(payload, len, sizeof(struct ProgressEntry))) < 0) {
            goto malformed;
        }
        nprogress = n;
        for (int i = 0; i < n; i++) {
            struct ProgressEntry e;
            memcpy(&e, body + i * sizeof(e), sizeof(e));
            progress[i].id = ntohl(e.player_id);
            progress[i].value = ntohl(e.percent);
        }
        break;

    case MSG_RESULTS:
        if ((n = read_count(payload, len, sizeof(struct ResultEntry))) < 0) {
            goto malformed;
        }
        nresults = n;
        for (int i = 0; i < n; i++) {
            memcpy(&results[i], body + i * sizeof(results[i]),
                   sizeof(results[i]));
            results[i].place = ntohl(results[i].place);
            results[i].wpm = ntohl(results[i].wpm);
            results[i].accuracy = ntohl(results[i].accuracy);
            results[i].name[NAME_FIELD_LEN - 1] = '\0';
        }
        state = C_LOBBY;
        am_ready = 0;
        if (bot_wpm) {
            send_ready();           /* bots always want another race */
        }
        break;

    case MSG_ERROR:
        snprintf(last_error, sizeof(last_error), "Server error: %.*s",
                 (int)(len > 4 ? len - 4 : 0), body);
        break;

    default:
        goto malformed;
    }
    return;

malformed:
    restore_tty();
    fprintf(stderr, "malformed message (type %u, %u bytes) from server\n",
            type, len);
    exit(1);
}

/* ---- connection -------------------------------------------------------- */

static int connect_to(const char *host, const char *port) {
    struct addrinfo hints, *res, *rp;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    int err = getaddrinfo(host, port, &hints, &res);
    if (err != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(err));
        exit(1);
    }
    int fd = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        fd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0) {
            continue;
        }
        if (connect(fd, rp->ai_addr, rp->ai_addrlen) == 0) {
            break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        fprintf(stderr, "Could not connect to %s:%s (%s). "
                "Is the server running?\n", host, port, strerror(errno));
        exit(1);
    }
    return fd;
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) {
        fprintf(stderr, "Usage: %s <host> <port> <name> [bot-wpm]\n",
                argv[0]);
        return 1;
    }
    size_t nlen = strlen(argv[3]);
    if (nlen == 0 || nlen > NAME_MAX_LEN) {
        fprintf(stderr, "Name must be 1-%d characters.\n", NAME_MAX_LEN);
        return 1;
    }
    if (argc == 5) {
        bot_wpm = atoi(argv[4]);
        if (bot_wpm <= 0 || bot_wpm > 300) {
            fprintf(stderr, "bot-wpm must be between 1 and 300\n");
            return 1;
        }
        srand((unsigned)getpid());
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    if (sigaction(SIGINT, &sa, NULL) < 0 ||
        sigaction(SIGTERM, &sa, NULL) < 0 ||
        signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal setup");
        return 1;
    }

    sock = connect_to(argv[1], argv[2]);
    send_or_die(MSG_JOIN, argv[3], (uint32_t)nlen);
    if (!bot_wpm) {
        enter_raw_mode();
    }

    struct MsgBuf in;
    msgbuf_init(&in);
    /* one key every (60 s / (wpm * 5 chars)) */
    long key_gap_ms = bot_wpm ? 60000L / (bot_wpm * 5L) : 0;

    while (1) {
        redraw();
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(sock, &readfds);
        int maxfd = sock;
        if (!bot_wpm) {
            FD_SET(STDIN_FILENO, &readfds);
        }

        /* Bots wake up when their next key is due. */
        struct timeval tv, *tvp = NULL;
        if (bot_wpm && state == C_RACING) {
            long wait = bot_next_key_ms - now_ms();
            if (wait < 0) {
                wait = 0;
            }
            tv.tv_sec = wait / 1000;
            tv.tv_usec = (wait % 1000) * 1000;
            tvp = &tv;
        }

        if (select(maxfd + 1, &readfds, NULL, NULL, tvp) < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            return 1;
        }

        if (FD_ISSET(sock, &readfds)) {
            ssize_t r = msgbuf_fill(sock, &in);
            if (r <= 0) {
                restore_tty();
                printf("\n%s\n", r == 0 ? "Server closed the connection."
                                        : "Lost connection to server.");
                return r == 0 ? 0 : 1;
            }
            uint32_t type, len;
            char payload[MAX_PAYLOAD];
            int got;
            while ((got = msgbuf_next(&in, &type, &len, payload)) != 0) {
                if (got < 0) {
                    restore_tty();
                    fprintf(stderr, "malformed header from server\n");
                    return 1;
                }
                handle_server_msg(type, payload, len);
            }
        }

        if (!bot_wpm && FD_ISSET(STDIN_FILENO, &readfds)) {
            char keys[64];
            ssize_t k = read(STDIN_FILENO, keys, sizeof(keys));
            if (k <= 0) {
                return 0;           /* stdin closed: quit */
            }
            for (ssize_t i = 0; i < k; i++) {
                if (state == C_RACING) {
                    type_char(keys[i]);
                } else if (state == C_LOBBY && keys[i] == 'r') {
                    send_ready();
                } else if (state == C_LOBBY && keys[i] == 'q') {
                    return 0;
                }
            }
        }

        if (bot_wpm && state == C_RACING && now_ms() >= bot_next_key_ms) {
            /* about 1 in 25 keys is a typo, to make accuracy realistic */
            type_char(rand() % 25 == 0 ? '~' : sentence[pos]);
            bot_next_key_ms += key_gap_ms;
        }
    }
}
