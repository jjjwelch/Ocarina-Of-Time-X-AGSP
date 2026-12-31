/* testgame.c -- the game's side of the test build (see testsdl.c):
 *   SB_ENTR=0x..[,0x..]  straight into those entrances, SB_STAY=n ticks in each (default: the last one for ever); SB_AGE=1: a child (0: grown up);
 *                        SB_TIME=0x8000: noon; SB_CS=0xFFF0: that cutscene
 *   SB_TOUR=a:b          the scenes a to b, each from its first way in, for SB_STAY ticks, and a picture at the end of each
 *   SB_POS="x y z yaw"   Link is put there, SB_AT ticks after he came (default 20)
 *   SB_PICK="x y"        what is drawn there (0..1) goes into oot.log, when a picture is taken (SB_TOUR)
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
    extern int gTestShoot;
    extern char gTestName[64];
    static int scene = -1, to;

    ticks++;
    if (getenv("SB_TOUR") && ticks >= 3 && (n == 0 || ticks - at >= env("SB_STAY", 60)))
    {
        if (scene < 0 && sscanf(getenv("SB_TOUR"), "%d:%d", &scene, &to) == 2) scene--;
        for (scene++; scene <= to; scene++)
        {
            for (i = 0; i < ENTR_MAX && gEntranceTable[i].scene != scene; i++) {}
            if (i < ENTR_MAX) break;
        }
        if (scene > to) { extern void arm_exit_now(void); printf("TEST: all scenes seen\n"); arm_exit_now(); }
        printf("TEST: scene %d\n", scene);
        go(i);
        at = ticks;
        n++;
    }
    if (scene >= 0 && ticks - at == env("SB_STAY", 60) - 6) { snprintf(gTestName, sizeof(gTestName), "_s%03d", scene); gTestShoot = gTestSwaps + 6; }
    {
        extern int gGfxPick;
        extern void gfx_pick(float x, float y, const char *(*named)(const void *));
        extern const char *T_named(const void *);
        float x, y;

        if (getenv("SB_PICK") && sscanf(getenv("SB_PICK"), "%f %f", &x, &y) == 2)
        {
            if (scene >= 0 && ticks - at == env("SB_STAY", 60) - 3) gfx_pick(x, y, T_named);
            gGfxPick = 1;
        }
    }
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
