#pragma once
#include <stdint.h>
#include <string.h>

/* The mouse device spans 800 x 600. Its events and the game camera script
 * use four units per device step. Round exactly as in sub_006794F0. */
static inline int focom_side_units(float horizontal) {
    return horizontal > 1.0f ? 4 * (int)(400.0f * (horizontal - 1.0f) + 0.5f) : 0;
}

enum { FOCOM_CAMERA_BYTES = 166675, FOCOM_CAMERA_OFFSET = 102162321 };
static inline uint32_t focom_script_hash(const unsigned char *data, unsigned size) {
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < size; ++i)
        hash = (hash ^ data[i]) * 16777619u;
    return hash;
}

static inline int focom_camera_script(const unsigned char *data) {
    return focom_script_hash(data, FOCOM_CAMERA_BYTES) == 0x16453512u;
}

typedef struct {
    uint32_t offset, size, hash, left;
} FocomRoom;

/* DE Update Camera uses four rectangles distinct from Game Cam Movement
 * Hotspots. Each line contains four integer operands spaced 12 bytes apart. */
static const FocomRoom focom_rooms[] = {
    {250817657, 63117, 0x1d49b1e7u, 0xc487}, /* Imperial briefing */
    {120724544, 73487, 0xfe9a1a2bu, 0xedbd}, /* Rebel briefing */
    {243636531, 10863, 0x699fc824u, 0x2963}, /* Imperial hangar */
    {139848134, 13752, 0x6d8eaa12u, 0x34a4}  /* Rebel hangar */
};
#define FOCOM_ROOM_COUNT (sizeof focom_rooms / sizeof focom_rooms[0])

static inline void focom_edge_operand(unsigned char *dest, uint32_t start,
                                      uint32_t length, uint32_t offset, int x) {
    for (unsigned j = 0; j < 4; ++j) {
        uint32_t index = offset + j - start;
        if (index < length) dest[index] = (unsigned char)((uint32_t)x >> (8*j));
    }
}

static inline void focom_room_edges(const FocomRoom *room, unsigned char *dest,
                                    uint32_t start, uint32_t length, int side) {
    const int bounds[4][2] = {
        {-side, 10-side}, {3190+side, 3400+side},
        {10-side, 3190+side}, {10-side, 3190+side}
    };
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t x = room->offset + room->left + 72*i;
        focom_edge_operand(dest, start, length, x, bounds[i][0]);
        focom_edge_operand(dest, start, length, x+24, bounds[i][1]);
    }
}

/* Adjust only the guest's copy of the verified DE camera script. A read
 * may include only part of an operand, or extend beyond the member. */
static inline void focom_camera_edges(unsigned char *dest, uint32_t start,
                                      uint32_t length, int side) {
    static const struct { unsigned offset; int original, direction; } edges[] = {
        {0x0d5e1,20,-1}, {0x0d5ed,3180,1},  /* Update drag selection */
        {0x19096,10,-1}, {0x190ba,3180,1},  /* Handle Cursor */
        {0x19635,10,-1}, {0x19641,3190,1},  /* Handle Drag Selection */
        {0x282b8,0,-1}, {0x282d0,10,-1},    /* left */
        {0x28300,3180,1}, {0x28318,3250,1}, /* right */
        {0x28348,0,-1}, {0x28360,3200,1},   /* top */
        {0x28390,0,-1}, {0x283a8,3200,1}    /* bottom */
    };
    for (unsigned i = 0; i < sizeof edges / sizeof edges[0]; ++i) {
        uint32_t offset = FOCOM_CAMERA_OFFSET + edges[i].offset;
        focom_edge_operand(dest, start, length, offset,
                           edges[i].original + side * edges[i].direction);
    }
}
