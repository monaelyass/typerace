/*
 * protocol.h - Wire protocol shared by the TypeRace server and client.
 *
 * Every message is an 8-byte header followed by `length` payload bytes:
 *
 *     +----------------+----------------+---------------------+
 *     | type (uint32)  | length (uint32)| payload (length B)  |
 *     +----------------+----------------+---------------------+
 *
 * Both header fields are sent in network byte order (htonl/ntohl).
 * Every uint32_t inside a payload is also in network byte order.
 * Variable-length strings are raw bytes, NOT null-terminated; their size
 * is implied by `length`. Names inside structs use a fixed 16-byte field
 * that is null-padded.
 *
 * Note: the skeleton of this file was generated with the help of Claude
 * (Anthropic, claude.ai) and then reviewed and edited by our group.
 */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>

/* ---- limits ----------------------------------------------------------- */
#define DEFAULT_PORT      52000
#define MAX_PLAYERS       8
#define MIN_PLAYERS       3      /* race starts once this many are READY */
#define NAME_MAX_LEN      15     /* bytes in a display name             */
#define NAME_FIELD_LEN    16     /* fixed-width name field (null-padded) */
#define MAX_SENTENCE_LEN  256    /* longest sentence, in bytes          */
#define MAX_PAYLOAD       1024   /* reject any header with a bigger length */
#define COUNTDOWN_SECS    3
#define RACE_TIME_LIMIT   120    /* seconds before unfinished players DNF */

/* ---- message types ---------------------------------------------------- */
enum MsgType {
    /* Client -> Server */
    MSG_JOIN = 1,         /* name, 1..NAME_MAX_LEN bytes                   */
    MSG_READY,            /* empty                                         */
    MSG_PROGRESS,         /* uint32 chars typed correctly so far           */
    MSG_FINISH,           /* uint32 typo count, then the typed text        */

    /* Server -> Client */
    MSG_WELCOME = 100,    /* uint32 your player id                         */
    MSG_LOBBY_UPDATE,     /* uint32 count, then count x LobbyEntry         */
    MSG_COUNTDOWN,        /* uint32 seconds left                           */
    MSG_RACE_START,       /* uint32 race id, then the sentence bytes       */
    MSG_PROGRESS_UPDATE,  /* uint32 count, then count x ProgressEntry      */
    MSG_RESULTS,          /* uint32 count, then count x ResultEntry        */
    MSG_ERROR             /* uint32 ErrorCode, then a short text           */
};

enum ErrorCode {
    ERR_BAD_TYPE = 1,     /* unknown message type, or not allowed now      */
    ERR_BAD_LENGTH,       /* length field invalid for this type            */
    ERR_BAD_NAME,         /* empty, too long, or already taken             */
    ERR_SERVER_FULL,
    ERR_BAD_PROGRESS,     /* went backwards or past the end of sentence    */
    ERR_BAD_FINISH        /* typed text does not match the sentence        */
};

/* ---- fixed-layout structs --------------------------------------------- */
/* Every field is a uint32_t or a char array whose size is a multiple of 4,
 * so the compiler adds no padding and the layout is the same on every
 * machine. Convert each uint32_t with htonl before sending and ntohl
 * after receiving. */

struct MsgHeader {
    uint32_t type;
    uint32_t length;
};

struct LobbyEntry {
    uint32_t player_id;
    uint32_t ready;                 /* 1 if ready for the next race */
    char     name[NAME_FIELD_LEN];  /* null-padded */
};

struct ProgressEntry {
    uint32_t player_id;
    uint32_t percent;               /* 0..100 */
};

struct ResultEntry {
    uint32_t player_id;
    uint32_t place;                 /* 1 = winner, 0 = did not finish */
    uint32_t wpm;
    uint32_t accuracy;              /* 0..100 */
    char     name[NAME_FIELD_LEN];  /* included so DNF players still show */
};

#define HEADER_SIZE ((int)sizeof(struct MsgHeader))

#endif /* PROTOCOL_H */
