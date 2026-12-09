#ifndef AUDIO_OUT_H
#define AUDIO_OUT_H

/* The sound device: a thread of its own asks fill for 48 kHz interleaved stereo float as the device takes it
 * (lead_ms: how long until the first frame asked for is heard), and stops the device after 2 s of fill
 * returning false (silence), until audio_out_play is called again.  The first call sets fill for good. */

#include <stdbool.h>
#include <stdint.h>

#define AUDIO_OUT_RATE 48000

typedef bool (*AudioOutFill)(float *out, int frames, double lead_ms, void *ud);
void audio_out_play(AudioOutFill fill, void *ud);
/* The rate fill's frames are at: the device's own mix rate once it is open (no conversion in Windows, whose
 * is a poorer one than ffmpeg's), AUDIO_OUT_RATE until then. */
int audio_out_rate(void);

/* A tab's sound on its way to the GPU process, which plays it (the tab's sandbox opens no sound device): a
 * ring of 48 kHz stereo float in memory both map (proto.h TgProps), the tab writing ahead of what the process
 * has read.  wr: frames written (the tab's); rd: frames read (the process's); skip_to: the tab's, frames before
 * it are not to be played (a pause, a seek: what was written ahead dropped); lead_ms: the process's, how long
 * until what it reads now is heard. */
#define AUDIO_RING_FRAMES 8192
typedef struct AudioRing {
    volatile uint64_t wr, rd, skip_to;
    volatile double lead_ms;
    volatile uint32_t rate;     /* (the process's: the device's rate, what the tab writes at; 0 not known) */
    uint32_t pad_;
    float pcm[AUDIO_RING_FRAMES][2];
} AudioRing;

#endif
