/*
 * Wire format between the Fazer's ESP32 and the head unit.
 *
 * This header is deliberately free of ESP-IDF includes so the VHAL side can
 * include the identical file rather than keeping a second copy of the layout in
 * sync by hand - two divergent copies of a wire format is a bug waiting to
 * happen, and it is the sort that shows up as a plausible-but-wrong reading on
 * the cluster rather than as a parse error.
 */
#ifndef FZC_PROTOCOL_H
#define FZC_PROTOCOL_H

#include <stdint.h>

#define FZC_MAGIC        0x31435A46u  /* 'F','Z','C','1' little-endian */
#define FZC_VERSION      1
#define FZC_PORT_DATA    7701
#define FZC_PORT_CONFIG  7702
#define FZC_BROADCAST    "192.168.4.255"

/* Status bits. The *_VALID bits are not decoration: a dead sensor and a real
 * zero are the same number on the wire, so the receiver must treat a clear
 * valid bit as "unavailable" and never as 0. */
#define FZC_F_IGNITION       0x0001u
#define FZC_F_ENGINE_RUNNING 0x0002u
#define FZC_F_NEUTRAL        0x0004u
#define FZC_F_GEAR_OK        0x0008u
#define FZC_F_TURN_LEFT      0x0010u
#define FZC_F_TURN_RIGHT     0x0020u
#define FZC_F_HEADLIGHT      0x0040u
#define FZC_F_HIGH_BEAM      0x0080u
#define FZC_F_SPEED_VALID    0x0100u
#define FZC_F_TACHO_VALID    0x0200u
#define FZC_F_FUEL_VALID     0x0400u
#define FZC_F_UNCALIBRATED   0x0800u

#define FZC_GEAR_UNKNOWN     0xFFu
#define FZC_GEAR_NEUTRAL     0x00u

/* 32 bytes, little-endian, no padding. Fixed layout rather than JSON because a
 * VHAL parses this 20 times a second and a struct costs no allocation. */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t flags;
    uint32_t seq;           /* monotonic, wraps; ordering + loss detection */
    uint32_t uptime_ms;     /* freshness independent of the phone's clock */
    uint16_t speed_cms;     /* cm/s */
    uint16_t rpm;
    uint16_t fuel_ml_div10; /* millilitres / 10 */
    uint8_t  gear;          /* 0 neutral, 1..5, 0xFF not estimable */
    uint8_t  reserved;
    uint32_t odo_m;         /* metres */
    uint32_t crc32;         /* over bytes 0..27 */
} fzc_frame_t;

/* Optional trailer after crc32: a 36-byte frame. Readers of version-1 frames take the first
 * 32 bytes and ignore it. The frame CRC does not cover it; the transport's integrity check
 * (MFIB MAC, UDP checksum) does. */
#define FZC_T_BATTERY_VALID  0x0001u

typedef struct __attribute__((packed)) {
    uint16_t battery_mv;    /* bike battery terminal voltage, millivolts */
    uint16_t flags;         /* FZC_T_* */
} fzc_trailer_t;

typedef struct __attribute__((packed)) {
    fzc_frame_t   frame;
    fzc_trailer_t trailer;
} fzc_frame_ext_t;

_Static_assert(sizeof(fzc_frame_ext_t) == 36, "fzc_frame_ext_t must stay 36 bytes");

_Static_assert(sizeof(fzc_frame_t) == 32, "fzc_frame_t must stay 32 bytes");

uint32_t fzc_crc32(const void *data, uint32_t len);

#endif /* FZC_PROTOCOL_H */
