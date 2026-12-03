/* Sampling profiler of the main thread (CYBER_SAMPLE=<path>; Windows). */
#ifndef CYBER_SAMPLER_H
#define CYBER_SAMPLER_H

#include <stdint.h>

/* Start sampling the calling thread (no-op unless CYBER_SAMPLE is set). */
void cyber_sampler_start(void);
/* Stop and write the samples. */
void cyber_sampler_stop(void);
/* (a console message: CYBER_SAMPLE_UNTIL=<prefix> stops sampling at the first that starts with it) */
void cyber_sampler_mark(const char *msg);
/* (CYBER_SAMPLE_WORKERS=1: the calling thread is sampled as well; the job pool's workers call it) */
void cyber_sampler_register_thread(void);
/* (set by the JS engine: the running JS frames, as text, for a sample) */
extern int (*cyber_sampler_js_frames)(char *buf, int n);
/* Validate the C heaps continuously and report the first damage with the
 * calling thread's stack (no-op unless CYBER_HEAPCHECK is set). */
void cyber_heapcheck_start(void);

#endif /* CYBER_SAMPLER_H */
