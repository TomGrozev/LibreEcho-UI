#ifndef LIBREECHO_AUDIOD_TARGET_H
#define LIBREECHO_AUDIOD_TARGET_H
/* Audio behaviour hooks.  The Makefile compiles
 * src/adapter/targets/$(TARGET)/audiod.c and defines LE_AUDIOD_TARGET only
 * when that source exists; audiod.c then calls these hooks instead of its
 * built-in MT8163 defaults.  A build with no target source compiles the
 * defaults and never includes this header.
 */
#include <stddef.h>

struct audio_hw;
struct snd_ctl_elem_id;
struct snd_ctl_elem_info;

/* Slots the shared daemon keeps for controls a target recognises by name. */
enum le_audiod_control_slot {
    LE_AUDIOD_CONTROL_AMPLIFIER_SWITCH,
    LE_AUDIOD_CONTROL_OUTPUT_ROUTE
};

/* Called for every enumerated element after the shared speaker-amplifier
 * match.  A target that recognises the element claims it and returns nonzero;
 * the shared matching then skips it. */
int le_audiod_target_claim_control(struct audio_hw *audio, const char *name,
                                   const struct snd_ctl_elem_id *id,
                                   const struct snd_ctl_elem_info *info);

/* Extra mixer writes after enumeration and before the first playback. */
void le_audiod_target_init_hardware(struct audio_hw *audio);

int le_audiod_target_master_volume(void);
double le_audiod_target_chirp_amplitude(void);

/* Helpers the target source calls back into the shared daemon. */
void le_audiod_claim_control(struct audio_hw *audio,
                             enum le_audiod_control_slot slot,
                             const struct snd_ctl_elem_id *id,
                             const struct snd_ctl_elem_info *info);

/* Resolve an element by name and write it: an enumerated control matches the
 * item name, any other control takes a decimal value.  Returns 0 on success. */
int le_audiod_write_control(struct audio_hw *audio, const char *name,
                            const char *value);
#endif
