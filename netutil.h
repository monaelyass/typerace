/*
 * netutil.h - Socket helpers shared by server and client.
 */
#ifndef NETUTIL_H
#define NETUTIL_H

#include <stdint.h>
#include <sys/types.h>
#include "protocol.h"

/* Write exactly n bytes, retrying on short writes and EINTR.
 * Returns n on success, -1 on error (errno set, e.g. EPIPE). */
ssize_t write_all(int fd, const void *buf, size_t n);

/* Read exactly n bytes, retrying on short reads and EINTR.
 * Returns n on success, 0 if the peer closed before n bytes arrived,
 * -1 on error. Only use this where blocking is OK (e.g. the client). */
ssize_t read_all(int fd, void *buf, size_t n);

/* Build a header (converted with htonl) and send header + payload.
 * Returns 0 on success, -1 on error. */
int send_msg(int fd, uint32_t type, const void *payload, uint32_t len);

/*
 * Per-connection receive buffer, for use with select().
 *
 * select() only tells us that SOME bytes are ready, not a whole message.
 * So we never block waiting for one client: msgbuf_fill() does a single
 * read() and stores whatever arrived, and msgbuf_next() hands back a
 * message only once all of its bytes are in the buffer.
 */
struct MsgBuf {
    char buf[HEADER_SIZE + MAX_PAYLOAD];
    int  used;
};

void msgbuf_init(struct MsgBuf *mb);

/* One read() into the buffer.
 * Returns >0 bytes read, 0 if the peer closed, -1 on error. */
ssize_t msgbuf_fill(int fd, struct MsgBuf *mb);

/* If a complete message is buffered, copy it out, remove it from the
 * buffer and return 1. Return 0 if more bytes are needed.
 * Return -1 if the header is invalid (length > MAX_PAYLOAD): the caller
 * should treat the connection as malformed and drop it.
 * On return 1, *type and *len are in host byte order and payload holds
 * len bytes (payload must have room for MAX_PAYLOAD bytes). */
int msgbuf_next(struct MsgBuf *mb, uint32_t *type, uint32_t *len,
                char *payload);

#endif /* NETUTIL_H */
