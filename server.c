/*
 * server.c - TypeRace server.
 *
 * Usage: ./server [port] [sentences-file]
 *   e.g. ./server 52000 sentences.txt
 *
 * Architecture: a single-process multiplexing server. One select() loop
 * watches the listening socket and every client socket, and wakes up at
 * least every TICK_MS so that timers (countdown, progress broadcasts,
 * race time limit) run even when nobody is typing.
 *
 * Game flow:  LOBBY --(>= MIN_PLAYERS ready)--> COUNTDOWN --> RACING
 *             RACING --(everyone finished, dropped, or timed out)--> LOBBY
 *
 * Note: this file was written with the help of Claude (Anthropic,
 * claude.ai) and then reviewed, tested and edited by our group.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "netutil.h"
#include "protocol.h"

#define TICK_MS        250     /* how often timers run                  */
#define MAX_SENTENCES  64

/* ---- state ------------------------------------------------------------- */

enum Phase { PH_LOBBY, PH_COUNTDOWN, PH_RACING };

enum PlayerState {
    PS_EMPTY,       /* slot unused                                  */
    PS_CONNECTED,   /* socket accepted, JOIN not received yet       */
    PS_JOINED       /* has a name; in the lobby and/or in a race    */
};

struct Player {
    int fd;                         /* -1 if this slot is free        */
    enum PlayerState state;
    uint32_t id;
    char name[NAME_FIELD_LEN];
    int ready;
    int race_idx;                   /* index into racers[], or -1     */
    struct MsgBuf in;               /* bytes of a partial message     */
};

/* One row per player taking part in the current race. Kept separately
 * from players[] so a player who disconnects still shows up as DNF. */
struct Racer {
    uint32_t id;
    char name[NAME_FIELD_LEN];
    uint32_t progress;              /* chars typed correctly          */
    int finished;
    int dropped;
    uint32_t place, wpm, accuracy;
};

static struct Player players[MAX_PLAYERS];
static uint32_t next_id = 1;

static enum Phase phase = PH_LOBBY;
static struct Racer racers[MAX_PLAYERS];
static int nracers = 0;
static uint32_t race_id = 0;
static uint32_t next_place = 1;
static long race_start_ms;
static int countdown_left;
static long next_countdown_ms;
static int progress_dirty = 0;      /* send PROGRESS_UPDATE next tick */
static int lobby_dirty = 0;         /* send LOBBY_UPDATE after this round */

static char sentences[MAX_SENTENCES][MAX_SENTENCE_LEN];
static int nsentences = 0;
static const char *sentence;        /* sentence for the current race  */
static uint32_t sentence_len;

/* ---- small helpers ----------------------------------------------------- */

static long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000L + tv.tv_usec / 1000;
}

static int joined(const struct Player *p) {
    return p->fd >= 0 && p->state == PS_JOINED;
}

/* Close a client's socket and free its slot. Never broadcasts directly,
 * because it may be called from inside a broadcast loop; instead it sets
 * lobby_dirty and the main loop broadcasts once it is safe. */
static void drop_player(struct Player *p, const char *why) {
    if (p->fd < 0) {
        return;
    }
    printf("[server] dropping player %u (%s): %s\n", p->id,
           p->name[0] ? p->name : "?", why);
    if (close(p->fd) < 0) {
        perror("close");
    }
    if (p->race_idx >= 0 && phase != PH_LOBBY) {
        struct Racer *r = &racers[p->race_idx];
        if (!r->finished) {
            r->dropped = 1;         /* shows as DNF in the results    */
            progress_dirty = 1;
        }
    }
    p->fd = -1;
    p->state = PS_EMPTY;
    p->race_idx = -1;
    lobby_dirty = 1;
}

/* Send one message to one player; drop them if the write fails. */
static int send_or_drop(struct Player *p, uint32_t type, const void *payload,
                        uint32_t len) {
    if (send_msg(p->fd, type, payload, len) < 0) {
        drop_player(p, errno == EPIPE ? "broken pipe" : "write failed");
        return -1;
    }
    return 0;
}

static void send_error(struct Player *p, uint32_t code, const char *text) {
    char buf[MAX_PAYLOAD];
    uint32_t ncode = htonl(code);
    size_t tlen = strlen(text);
    memcpy(buf, &ncode, sizeof(ncode));
    memcpy(buf + sizeof(ncode), text, tlen);
    /* Ignore failure: the caller drops this client right after. */
    (void)send_msg(p->fd, MSG_ERROR, buf, (uint32_t)(sizeof(ncode) + tlen));
}

/* Reject a client's message: tell them why, then disconnect them. */
static void reject(struct Player *p, uint32_t code, const char *text) {
    send_error(p, code, text);
    drop_player(p, text);
}

/* Send a message to every player who has joined. */
static void broadcast(uint32_t type, const void *payload, uint32_t len) {
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (joined(&players[i])) {
            send_or_drop(&players[i], type, payload, len);
        }
    }
}

static void put_u32(char *buf, size_t *off, uint32_t v) {
    uint32_t n = htonl(v);
    memcpy(buf + *off, &n, sizeof(n));
    *off += sizeof(n);
}

/* ---- outgoing messages ------------------------------------------------- */

static void broadcast_lobby(void) {
    char buf[MAX_PAYLOAD];
    size_t off = sizeof(uint32_t);  /* leave room for the count */
    uint32_t count = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        struct Player *p = &players[i];
        if (!joined(p)) {
            continue;
        }
        struct LobbyEntry e;
        memset(&e, 0, sizeof(e));
        e.player_id = htonl(p->id);
        e.ready = htonl((uint32_t)p->ready);
        memcpy(e.name, p->name, NAME_FIELD_LEN);
        memcpy(buf + off, &e, sizeof(e));
        off += sizeof(e);
        count++;
    }
    size_t zero = 0;
    put_u32(buf, &zero, count);
    broadcast(MSG_LOBBY_UPDATE, buf, (uint32_t)off);
}

static void broadcast_progress(void) {
    char buf[MAX_PAYLOAD];
    size_t off = sizeof(uint32_t);
    uint32_t count = 0;
    for (int i = 0; i < nracers; i++) {
        struct Racer *r = &racers[i];
        if (r->dropped) {
            continue;
        }
        struct ProgressEntry e;
        e.player_id = htonl(r->id);
        e.percent = htonl(r->progress * 100 / sentence_len);
        memcpy(buf + off, &e, sizeof(e));
        off += sizeof(e);
        count++;
    }
    size_t zero = 0;
    put_u32(buf, &zero, count);
    broadcast(MSG_PROGRESS_UPDATE, buf, (uint32_t)off);
}

/* ---- game flow --------------------------------------------------------- */

static int count_ready(void) {
    int n = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (joined(&players[i]) && players[i].ready) {
            n++;
        }
    }
    return n;
}

static void start_countdown(void) {
    phase = PH_COUNTDOWN;
    countdown_left = COUNTDOWN_SECS;
    next_countdown_ms = now_ms();   /* send "3" on the next tick */
    printf("[server] %d players ready, starting countdown\n", count_ready());
}

/* Ready players become racers and everyone who joined gets RACE_START. */
static void start_race(void) {
    sentence = sentences[race_id % (uint32_t)nsentences];
    sentence_len = (uint32_t)strlen(sentence);
    race_id++;
    nracers = 0;
    next_place = 1;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        struct Player *p = &players[i];
        p->race_idx = -1;
        if (joined(p) && p->ready) {
            struct Racer *r = &racers[nracers];
            memset(r, 0, sizeof(*r));
            r->id = p->id;
            memcpy(r->name, p->name, NAME_FIELD_LEN);
            p->race_idx = nracers++;
        }
    }
    phase = PH_RACING;
    race_start_ms = now_ms();
    printf("[server] race %u started with %d racers: \"%s\"\n", race_id,
           nracers, sentence);

    char buf[MAX_PAYLOAD];
    size_t off = 0;
    put_u32(buf, &off, race_id);
    memcpy(buf + off, sentence, sentence_len);
    off += sentence_len;
    /* Only racers get RACE_START; anyone else in the lobby just watches
     * the PROGRESS_UPDATEs. */
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (joined(&players[i]) && players[i].race_idx >= 0) {
            send_or_drop(&players[i], MSG_RACE_START, buf, (uint32_t)off);
        }
    }
    progress_dirty = 1;
}

/* Send RESULTS to everyone and go back to the lobby. */
static void end_race(void) {
    char buf[MAX_PAYLOAD];
    size_t off = 0;
    put_u32(buf, &off, (uint32_t)nracers);
    for (int i = 0; i < nracers; i++) {
        struct Racer *r = &racers[i];
        struct ResultEntry e;
        memset(&e, 0, sizeof(e));
        e.player_id = htonl(r->id);
        e.place = htonl(r->finished ? r->place : 0);
        e.wpm = htonl(r->finished ? r->wpm : 0);
        e.accuracy = htonl(r->finished ? r->accuracy : 0);
        memcpy(e.name, r->name, NAME_FIELD_LEN);
        memcpy(buf + off, &e, sizeof(e));
        off += sizeof(e);
        printf("[server]   %-15s %s %u wpm %u%%\n", r->name,
               r->finished ? "finished" : "DNF", r->wpm, r->accuracy);
    }
    printf("[server] race %u over\n", race_id);
    broadcast(MSG_RESULTS, buf, (uint32_t)off);

    phase = PH_LOBBY;
    nracers = 0;
    for (int i = 0; i < MAX_PLAYERS; i++) {
        players[i].ready = 0;
        players[i].race_idx = -1;
    }
    lobby_dirty = 1;
}

/* True once no racer is still typing. */
static int race_over(void) {
    for (int i = 0; i < nracers; i++) {
        if (!racers[i].finished && !racers[i].dropped) {
            return 0;
        }
    }
    return 1;
}

/* Called about every TICK_MS, whether or not any client sent anything. */
static void on_tick(void) {
    long now = now_ms();
    if (phase == PH_COUNTDOWN && now >= next_countdown_ms) {
        if (count_ready() < MIN_PLAYERS) {
            printf("[server] too few players left, countdown cancelled\n");
            phase = PH_LOBBY;
            lobby_dirty = 1;
        } else if (countdown_left > 0) {
            uint32_t n = htonl((uint32_t)countdown_left);
            broadcast(MSG_COUNTDOWN, &n, sizeof(n));
            countdown_left--;
            next_countdown_ms += 1000;
        } else {
            start_race();
        }
    } else if (phase == PH_RACING) {
        if (now - race_start_ms > RACE_TIME_LIMIT * 1000L) {
            printf("[server] time limit reached\n");
            end_race();         /* unfinished racers are DNF */
        } else if (race_over()) {
            if (progress_dirty) {
                broadcast_progress();
                progress_dirty = 0;
            }
            end_race();
        } else if (progress_dirty) {
            broadcast_progress();
            progress_dirty = 0;
        }
    }
}

/* ---- message handlers -------------------------------------------------- */

static void handle_join(struct Player *p, const char *payload, uint32_t len) {
    if (p->state != PS_CONNECTED) {
        reject(p, ERR_BAD_TYPE, "already joined");
        return;
    }
    if (len == 0 || len > NAME_MAX_LEN || memchr(payload, '\0', len)) {
        reject(p, ERR_BAD_NAME, "name must be 1-15 bytes");
        return;
    }
    for (int i = 0; i < MAX_PLAYERS; i++) {
        if (joined(&players[i]) && strlen(players[i].name) == len &&
            memcmp(players[i].name, payload, len) == 0) {
            reject(p, ERR_BAD_NAME, "name already taken");
            return;
        }
    }
    memset(p->name, 0, sizeof(p->name));
    memcpy(p->name, payload, len);
    p->state = PS_JOINED;

    uint32_t nid = htonl(p->id);
    if (send_or_drop(p, MSG_WELCOME, &nid, sizeof(nid)) < 0) {
        return;
    }
    printf("[server] player %u joined as \"%s\"\n", p->id, p->name);
    lobby_dirty = 1;
}

static void handle_ready(struct Player *p, uint32_t len) {
    if (len != 0) {
        reject(p, ERR_BAD_LENGTH, "READY has no payload");
        return;
    }
    if (p->ready) {
        return;                     /* pressing ready twice is harmless */
    }
    p->ready = 1;
    lobby_dirty = 1;
    if (phase == PH_LOBBY && count_ready() >= MIN_PLAYERS) {
        start_countdown();
    }
    /* If a race is already running, this player waits for the next one. */
}

static void handle_progress(struct Player *p, const char *payload,
                            uint32_t len) {
    if (phase != PH_RACING || p->race_idx < 0) {
        reject(p, ERR_BAD_TYPE, "PROGRESS outside a race");
        return;
    }
    if (len != sizeof(uint32_t)) {
        reject(p, ERR_BAD_LENGTH, "PROGRESS must be 4 bytes");
        return;
    }
    uint32_t chars;
    memcpy(&chars, payload, sizeof(chars));
    chars = ntohl(chars);
    struct Racer *r = &racers[p->race_idx];
    if (r->finished) {
        return;                     /* late message after FINISH: ignore */
    }
    if (chars < r->progress || chars > sentence_len) {
        reject(p, ERR_BAD_PROGRESS, "progress out of range");
        return;
    }
    if (chars != r->progress) {
        r->progress = chars;
        progress_dirty = 1;         /* batched into the next tick */
    }
}

static void handle_finish(struct Player *p, const char *payload,
                          uint32_t len) {
    if (phase != PH_RACING || p->race_idx < 0) {
        reject(p, ERR_BAD_TYPE, "FINISH outside a race");
        return;
    }
    if (len < sizeof(uint32_t)) {
        reject(p, ERR_BAD_LENGTH, "FINISH too short");
        return;
    }
    struct Racer *r = &racers[p->race_idx];
    if (r->finished) {
        reject(p, ERR_BAD_TYPE, "already finished");
        return;
    }
    uint32_t typos;
    memcpy(&typos, payload, sizeof(typos));
    typos = ntohl(typos);
    const char *text = payload + sizeof(uint32_t);
    uint32_t tlen = len - (uint32_t)sizeof(uint32_t);
    if (tlen != sentence_len || memcmp(text, sentence, tlen) != 0) {
        reject(p, ERR_BAD_FINISH, "typed text does not match sentence");
        return;
    }

    /* Time the race on the SERVER's clock, so a client cannot lie about
     * its speed. WPM uses the standard 5 characters = 1 word. */
    long ms = now_ms() - race_start_ms;
    if (ms < 1) {
        ms = 1;
    }
    r->finished = 1;
    r->progress = sentence_len;
    r->place = next_place++;
    r->wpm = (uint32_t)((sentence_len / 5.0) / (ms / 60000.0) + 0.5);
    r->accuracy = sentence_len * 100 / (sentence_len + typos);
    progress_dirty = 1;
    printf("[server] %s finished #%u: %u wpm, %u%% accuracy\n", r->name,
           r->place, r->wpm, r->accuracy);
}

/* Route one complete message to its handler. */
static void dispatch(struct Player *p, uint32_t type, const char *payload,
                     uint32_t len) {
    if (p->state == PS_CONNECTED && type != MSG_JOIN) {
        reject(p, ERR_BAD_TYPE, "must JOIN first");
        return;
    }
    switch (type) {
    case MSG_JOIN:
        handle_join(p, payload, len);
        break;
    case MSG_READY:
        handle_ready(p, len);
        break;
    case MSG_PROGRESS:
        handle_progress(p, payload, len);
        break;
    case MSG_FINISH:
        handle_finish(p, payload, len);
        break;
    default:
        reject(p, ERR_BAD_TYPE, "unknown message type");
        break;
    }
}

/* ---- setup ------------------------------------------------------------- */

static void load_sentences(const char *path) {
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        perror(path);
        exit(1);
    }
    char line[MAX_PAYLOAD];
    while (nsentences < MAX_SENTENCES && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        size_t n = strlen(line);
        if (n == 0) {
            continue;
        }
        if (n >= MAX_SENTENCE_LEN) {
            fprintf(stderr, "skipping sentence longer than %d bytes\n",
                    MAX_SENTENCE_LEN - 1);
            continue;
        }
        strcpy(sentences[nsentences++], line);
    }
    if (fclose(f) != 0) {
        perror("fclose");
    }
    if (nsentences == 0) {
        fprintf(stderr, "%s has no usable sentences\n", path);
        exit(1);
    }
}

static int make_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        exit(1);
    }
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        perror("setsockopt");
        exit(1);
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        exit(1);
    }
    if (listen(fd, MAX_PLAYERS) < 0) {
        perror("listen");
        exit(1);
    }
    return fd;
}

static void accept_client(int listen_fd) {
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) {
        perror("accept");           /* not fatal: keep serving others */
        return;
    }
    for (int i = 0; i < MAX_PLAYERS; i++) {
        struct Player *p = &players[i];
        if (p->fd < 0) {
            memset(p, 0, sizeof(*p));
            p->fd = cfd;
            p->state = PS_CONNECTED;
            p->id = next_id++;
            p->race_idx = -1;
            msgbuf_init(&p->in);
            return;
        }
    }
    struct Player full = {.fd = cfd};
    send_error(&full, ERR_SERVER_FULL, "server full");
    close(cfd);
    printf("[server] refused a connection: server full\n");
}

/* Read whatever bytes are waiting from one client and handle every
 * complete message they contain. Does exactly one read(), so a client
 * that sends half a message can never block the server. */
static void read_client(struct Player *p) {
    ssize_t r = msgbuf_fill(p->fd, &p->in);
    if (r == 0) {
        drop_player(p, "disconnected");
        return;
    }
    if (r < 0) {
        drop_player(p, errno == ECONNRESET ? "connection reset"
                                           : "read error");
        return;
    }
    uint32_t type, len;
    char payload[MAX_PAYLOAD];
    int got;
    while (p->fd >= 0 &&
           (got = msgbuf_next(&p->in, &type, &len, payload)) != 0) {
        if (got < 0) {
            reject(p, ERR_BAD_LENGTH, "payload too large");
            return;
        }
        dispatch(p, type, payload, len);
    }
}

/* ---- main loop --------------------------------------------------------- */

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;
    const char *sfile = (argc > 2) ? argv[2] : "sentences.txt";
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "Usage: %s [port] [sentences-file]\n", argv[0]);
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);   /* flush log lines right away */
    load_sentences(sfile);

    /* Writing to a closed socket should return EPIPE, not kill us. */
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("signal");
        return 1;
    }

    for (int i = 0; i < MAX_PLAYERS; i++) {
        players[i].fd = -1;
        players[i].state = PS_EMPTY;
        players[i].race_idx = -1;
    }

    int listen_fd = make_listener(port);
    printf("[server] listening on port %d with %d sentences\n", port,
           nsentences);

    long last_tick = now_ms();
    while (1) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(listen_fd, &readfds);
        int maxfd = listen_fd;
        for (int i = 0; i < MAX_PLAYERS; i++) {
            if (players[i].fd >= 0) {
                FD_SET(players[i].fd, &readfds);
                if (players[i].fd > maxfd) {
                    maxfd = players[i].fd;
                }
            }
        }

        struct timeval tv = {0, TICK_MS * 1000};
        if (select(maxfd + 1, &readfds, NULL, NULL, &tv) < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("select");
            return 1;
        }

        if (FD_ISSET(listen_fd, &readfds)) {
            accept_client(listen_fd);
        }
        for (int i = 0; i < MAX_PLAYERS; i++) {
            if (players[i].fd >= 0 && FD_ISSET(players[i].fd, &readfds)) {
                read_client(&players[i]);
            }
        }

        long now = now_ms();
        if (now - last_tick >= TICK_MS) {
            on_tick();
            last_tick = now;
        }
        /* Loop, because a broadcast can drop a player and dirty it again. */
        while (lobby_dirty) {
            lobby_dirty = 0;
            broadcast_lobby();
        }
    }
}
