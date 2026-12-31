/* testgame.c -- the game's side of the test build (see testsdl.c):
 *   SB_ENTR=0x..[,0x..]  straight into those entrances, SB_STAY=n ticks in each (default: the last one for ever); SB_AGE=1: a child (0: grown up);
 *                        SB_TIME=0x8000: noon; SB_CS=0xFFF0: that cutscene
 *   SB_POS="x y z yaw"   Link is put there, SB_AT ticks after he came (default 20)
 *   SB_ITEM=n            that item is given */
#include <libultraship/libultra.h>
#include "global.h"
#include "soh/Enhancements/game-interactor/GameInteractor_Hooks.h"
extern int gTestSwaps;
extern GameState *gGameState;
extern PlayState *gPlayState;
void Graph_ProcessGfxCommands(Gfx *commands);
void Sram_InitDebugSave(void);
static int env(const char *n, int def) { const char *p = getenv(n); return p ? (int)strtol(p, 0, 0) : def; }

static void go(int entrance)
{
    gSaveContext.fileNum = 0xFF;
    Sram_InitDebugSave();
    gSaveContext.magicFillTarget = gSaveContext.magic;
    gSaveContext.magic = 0;
    gSaveContext.magicCapacity = 0;
    gSaveContext.magicLevel = gSaveContext.magic;
    GameInteractor_ExecuteOnLoadGame(gSaveContext.fileNum);
    for (int i = 0; i < ARRAY_COUNT(gSaveContext.buttonStatus); i++) gSaveContext.buttonStatus[i] = BTN_ENABLED;
    gSaveContext.forceRisingButtonAlphas = gSaveContext.nextHudVisibilityMode = gSaveContext.hudVisibilityMode = gSaveContext.hudVisibilityModeTimer = 0;
    gSaveContext.gameMode = GAMEMODE_NORMAL;
    gSaveContext.linkAge = env("SB_AGE", 0);
    gSaveContext.dayTime = gSaveContext.skyboxTime = env("SB_TIME", 0x8000);
    gSaveContext.nightFlag = gSaveContext.dayTime > 0xC000 || gSaveContext.dayTime < 0x4555;
    gSaveContext.cutsceneIndex = env("SB_CS", 0);
    gSaveContext.nextCutsceneIndex = 0xFFEF;
    gSaveContext.entranceIndex = entrance;
    gSaveContext.respawnFlag = 0;
    gSaveContext.respawn[RESPAWN_MODE_DOWN].entranceIndex = ENTR_LOAD_OPENING;
    gSaveContext.seqId = (u8)NA_BGM_DISABLED;
    gSaveContext.natureAmbienceId = 0xFF;
    gSaveContext.showTitleCard = true;
    gWeatherMode = 0;
    gGameState->running = false;
    SET_NEXT_GAMESTATE(gGameState, Play_Init, PlayState);
    printf("TEST: entrance %x at %d\n", entrance, gTestSwaps);
}

void T_process(Gfx *commands)
{
    static int ticks, at, n;
    const char *p = getenv("SB_ENTR"), *q;
    int i;

    ticks++;
    if (p && ticks >= 3 && (n == 0 || (getenv("SB_STAY") && ticks - at >= env("SB_STAY", 60))))
    {
        for (q = p, i = 0; q && i < n; i++) q = strchr(q, ',') ? strchr(q, ',') + 1 : NULL;
        if (q) { go((int)strtol(q, 0, 0)); at = ticks; n++; }
        else if (getenv("SB_STAY")) { extern void arm_exit_now(void); printf("TEST: all entrances seen\n"); arm_exit_now(); }
    }
    if (n && gPlayState && gGameState == &gPlayState->state)
    {
        Player *pl = GET_PLAYER(gPlayState);
        float x, y, z, a;

        if ((q = getenv("SB_POS")) && pl && ticks - at == env("SB_AT", 20) && sscanf(q, "%f %f %f %f", &x, &y, &z, &a) == 4)
        {
            pl->actor.world.pos.x = pl->actor.home.pos.x = pl->actor.prevPos.x = x;
            pl->actor.world.pos.y = pl->actor.home.pos.y = pl->actor.prevPos.y = y;
            pl->actor.world.pos.z = pl->actor.home.pos.z = pl->actor.prevPos.z = z;
            pl->actor.shape.rot.y = pl->actor.world.rot.y = (s16)(a * 65536.0f / 360.0f);
        }
        if (getenv("SB_ITEM") && ticks - at == 25) Item_Give(gPlayState, env("SB_ITEM", 0));
    }
    Graph_ProcessGfxCommands(commands);
}
