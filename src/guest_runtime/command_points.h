#ifndef FOCOM_COMMAND_POINTS_H
#define FOCOM_COMMAND_POINTS_H

#include <stdint.h>
#include <string.h>

/* German GamePP scripts. The upper word of an array operand is a declaration
 * index, not a byte offset. The VM resolves it to a slot in the owner's data.
 * Require the matching layout AND the actual element returned by the VM. */
enum {
    CP_OPENING_WORDS = 2128, CP_PLAYER_IS_HUMAN = 0x017A0025,
    CP_MISSION_WORDS = 1280, CP_HANGAR_BAY = 0x00980025,
    CP_BOOT_WORDS = 602, CP_SHUFFLED_SLOTS = 0x00690025,
    CP_FINANCE_WORDS = 160, CP_COMMAND_PTS = 0x001C0025,
    CP_PLAYER_TEAM = 15, CP_FIRST_BALANCE = 146, CP_TEAMS = 4
};

typedef enum { CP_INACTIVE, CP_SKIRMISH, CP_SCENARIO } FocomPointsTarget;

typedef struct {
    int single_player;
    FocomPointsTarget target;
} FocomPointsMode;

/* Return true only for a refill. No retained guest pointers across maps.
 * Both skirmish and multiplayer use the shared multiplayer booter. */
static inline int focom_refill_points(FocomPointsMode *mode, uint32_t node,
                                     uint32_t *v, uint32_t words, uint32_t slot) {
    if (node == CP_PLAYER_IS_HUMAN && words == CP_OPENING_WORDS) {
        /* Opening.gtx: isSinglePlayerGame and isStandAlone. */
        mode->single_player = v[54] == 1 && v[55] == 1;
        mode->target = CP_INACTIVE;
        return 0;
    }
    if (node == CP_SHUFFLED_SLOTS && words == CP_BOOT_WORDS) {
        /* mpbootnames.gtx: Number of Players. Campaigns skip this stage. */
        mode->target = mode->single_player && v[25] >= 2 && v[25] <= CP_TEAMS
                     ? CP_SKIRMISH : CP_INACTIVE;
        return 0;
    }
    if (node == CP_HANGAR_BAY && words == CP_MISSION_WORDS) {
        /* missionNames.gtx looks up HangarBay[mission] when starting a mission.
         * feState distinguishes replaying a scenario (0) from advancing the
         * campaign (1). Ignore the startup enumeration and multiplayer maps. */
        if (v[3] == 1 && v[35] == 24 && v[52] == 54 && slot >= 414 && slot < 414 + v[35])
            mode->target = mode->single_player && v[45] == 0 ? CP_SCENARIO : CP_INACTIVE;
        return 0;
    }
    if (mode->target == CP_INACTIVE || node != CP_COMMAND_PTS || words != CP_FINANCE_WORDS)
        return 0;

    /* INTRFACE.gtx: drawCommandPts, isNetBooted, missionDone, MaxPlayers,
     * PlayerTeam and the count preceding CommandPts[4]. The game refreshes
     * the HUD integer from this float after the debit. Leave unitsLeft,
     * unitsMax, score, multipliers and all other teams alone. */
    if (v[2] != 1 || v[4] != (uint32_t)(mode->target == CP_SKIRMISH) ||
        v[5] != 0 || v[14] != CP_TEAMS ||
        v[CP_FIRST_BALANCE - 1] != CP_TEAMS || v[CP_PLAYER_TEAM] >= CP_TEAMS ||
        slot != CP_FIRST_BALANCE + v[CP_PLAYER_TEAM])
        return 0;
    float balance;
    const float minimum = 9999.0f;
    memcpy(&balance, &v[slot], sizeof balance);
    if (!(balance >= 0.0f && balance < minimum)) return 0;
    memcpy(&v[slot], &minimum, sizeof minimum);
    return 1;
}

#endif
