/* Beer OpenGL (BGL): diagnostics. */
#include "bgl_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Each unimplemented GL function is reported once per process (BEER_GL_LOG=0 silences the report). */
void bgl_unimplemented(const char *name)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static const char *seen[2048];
    static unsigned count;
    static int enabled = -1;
    if (enabled < 0) {
        const char *env = getenv("BEER_GL_LOG");
        enabled = !env || strcmp(env, "0");
    }
    if (!enabled) return;
    pthread_mutex_lock(&lock);
    int known = 0;
    for (unsigned i = 0; i < count && !known; ++i) known = seen[i] == name;   /* names are string literals */
    if (!known && count < sizeof(seen) / sizeof(seen[0])) seen[count++] = name;
    pthread_mutex_unlock(&lock);
    if (!known) fprintf(stderr, "[GL] unimplemented: %s\n", name);
}
