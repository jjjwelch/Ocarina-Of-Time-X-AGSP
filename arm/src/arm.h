/* arm.h -- what Platform/arm's files share. */
#ifndef ARM_H
#define ARM_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
int arm_cfg_int(const char *key, int def);              /* oot.ini (next to the program): key=value lines */
void arm_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));       /* oot.log; the last run's is oot.prev.log */
void arm_log_flush(void);
uint64_t arm_now_ms(void);
void arm_exit_now(void);
void arm_fpu_setup(void);                               /* every thread that runs the game's code */
void arm_display_beat(double us);                       /* the display showed a picture then */

void arm_pads_init(void);                               /* arm_pads.c */
void gfx_init(void);                                    /* gfx_arm.c */

/* ---- the game's pace (arm_sys.c): it is described in fields, the display's 60ths of a second */
int arm_pace(int fields);                               /* waits until so many have gone by since the last call; says how many did */
void arm_pace_reset(void);                              /* something was loaded: the time it took is not game time */
void arm_picture_done(void);                            /* once a picture, after it is handed over */
#ifdef __cplusplus
}
#endif
#endif
