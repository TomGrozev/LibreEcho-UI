#ifndef LIBREECHO_LISTENING_RING_H
#define LIBREECHO_LISTENING_RING_H

/*
 * Listening cue shared by the wake indicator and the local voice pipeline.
 *
 * By default this sends default_args (the caller's existing cue, e.g. the
 * red wake pulse) to ledd unchanged.  When the owner has turned on the
 * directional listening ring (ledd status "listening_direction":true), it
 * instead shows an Alexa-style ring: the whole ring in the Listening theme
 * colour with a brighter segment pointing at micd's selected talker beam.
 * A missing or diffuse direction falls back to the solid ring rather than
 * pointing at noise.
 *
 * This is a best-effort visual cue.  It asks ledd for its status, and only
 * with the option on queries micd's beam snapshot (no audio, 40 ms bound),
 * then sends one ledd pattern; no audio path, no thread.  The calls block
 * briefly, so wake paths must publish their event before calling this.
 *
 * led_socket is the ledd socket, owner the ledd pattern owner (e.g.
 * "wakeword" or "voice-listening"; it must match the owner in default_args),
 * and default_args the complete ledd "pattern" arguments for the default cue.
 */
int le_listening_ring_show(const char *led_socket, const char *owner,
                           const char *default_args);

#endif
