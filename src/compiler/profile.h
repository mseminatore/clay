#ifndef CLAY_PROFILE_H
#define CLAY_PROFILE_H

/* clay --profile: samples what the program is running, a sample a millisecond
 * of elapsed time, and writes folded stacks to path when it ends. program names
 * the bottom frame. Returns non-zero (with a message) if path can't be written. */
int clay_profile_start(const char *path, const char *program);

/* Write the profile, if one was started: called by the thread that started it,
 * before that ends (System exit writes it too) */
void clay_profile_stop(void);

#endif
