/*
 * netutil.c - Socket helpers shared by server and client.
 */
#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "netutil.h"

ssize_t write_all(int fd, const void *buf, size_t n) {
    const char *p = buf;
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, p + done, n - done);
        if (w < 0) {
            if (errno == EINTR) {
                continue;           /* interrupted by a signal: retry */
            }
            return -1;              /* real error, e.g. EPIPE */
        }
        done += (size_t)w;          /* short write: send the rest */
    }
    return (ssize_t)done;
}

ssize_t read_all(int fd, void *buf, size_t n) {
    char *p = buf;
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, p + done, n - done);
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (r == 0) {
            return 0;               /* peer closed mid-message */
        }
        done += (size_t)r;
    }
    return (ssize_t)done;
}

int send_msg(int fd, uint32_t type, const void *payload, uint32_t len) {
    struct MsgHeader h;
    h.type = htonl(type);
    h.length = htonl(len);
    if (write_all(fd, &h, sizeof(h)) != (ssize_t)sizeof(h)) {
        return -1;
    }
    if (len > 0 && write_all(fd, payload, len) != (ssize_t)len) {
        return -1;
    }
    return 0;
}

void msgbuf_init(struct MsgBuf *mb) {
    mb->used = 0;
}

ssize_t msgbuf_fill(int fd, struct MsgBuf *mb) {
    size_t room = sizeof(mb->buf) - (size_t)mb->used;
    ssize_t r;
    do {
        r = read(fd, mb->buf + mb->used, room);
    } while (r < 0 && errno == EINTR);
    if (r > 0) {
        mb->used += (int)r;
    }
    return r;
}

int msgbuf_next(struct MsgBuf *mb, uint32_t *type, uint32_t *len,
                char *payload) {
    if (mb->used < HEADER_SIZE) {
        return 0;                   /* header not complete yet */
    }
    struct MsgHeader h;
    memcpy(&h, mb->buf, sizeof(h));
    uint32_t t = ntohl(h.type);
    uint32_t l = ntohl(h.length);
    if (l > MAX_PAYLOAD) {
        return -1;                  /* malformed: would overflow buffer */
    }
    int total = HEADER_SIZE + (int)l;
    if (mb->used < total) {
        return 0;                   /* payload not complete yet */
    }
    memcpy(payload, mb->buf + HEADER_SIZE, l);
    /* shift any bytes of the next message to the front */
    memmove(mb->buf, mb->buf + total, (size_t)(mb->used - total));
    mb->used -= total;
    *type = t;
    *len = l;
    return 1;
}
