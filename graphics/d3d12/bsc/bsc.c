/* Beer shader compiler (BSC): mode switch and result counters. */
#include "bsc.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int bsc_mode(void)
{
    static int mode = -1;
    if (mode < 0) {
        const char *v = getenv("BEER_SHADER_TRANSLATOR");
        int m = BSC_MODE_OFF;
        if (v && !strcmp(v, "beer")) m = BSC_MODE_FALLBACK;
        else if (v && !strcmp(v, "beer-strict")) m = BSC_MODE_STRICT;
        else if (v && *v && strcmp(v, "off") && strcmp(v, "0") && strcmp(v, "dxil-spirv"))
            fprintf(stderr, "[BSC] unknown BEER_SHADER_TRANSLATOR=%s (off, beer, beer-strict): off\n", v);
        if (m != BSC_MODE_OFF)
            fprintf(stderr, "[BSC] Beer shader translator enabled for DXIL (%s)\n",
                    m == BSC_MODE_STRICT ? "strict: no fallback" : "falls back to dxil-spirv per shader");
        mode = m;
    }
    return mode;
}

/* BEER_BSC_ONLY / BEER_BSC_SKIP: comma-separated shader hashes (hex) BSC translates / leaves to dxil-spirv, for
 * bisecting a misbehaving translation in a game (BEER_BSC_LOG=1 lists every shader BSC translated). */
static int hash_listed(const char *list, uint64_t hash)
{
    for (const char *p = list; p && *p; ) {
        char *end;
        const unsigned long long v = strtoull(p, &end, 16);
        if (end == p) break;
        if (v == hash) return 1;
        p = *end ? end + 1 : end;
    }
    return 0;
}

int bsc_wants(uint64_t shader_hash)
{
    const char *only = getenv("BEER_BSC_ONLY"), *skip = getenv("BEER_BSC_SKIP");
    if (only && *only && !hash_listed(only, shader_hash)) return 0;
    if (skip && *skip && hash_listed(skip, shader_hash)) return 0;
    return 1;
}

void bsc_log_translated(uint64_t shader_hash, size_t spirv_size)
{
    static int on = -1;
    if (on < 0) { const char *v = getenv("BEER_BSC_LOG"); on = v && *v && *v != '0'; }
    if (on) fprintf(stderr, "[BSC] translated %016llx (%zu bytes%s)\n", (unsigned long long)shader_hash, spirv_size,
                    bsc_last_flat ? ", state machine" : "");
}

#define BSC_REASONS 32
static pthread_mutex_t g_stats_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned g_ok, g_fail;
static struct { char reason[96]; unsigned n; } g_reasons[BSC_REASONS];
static unsigned g_reason_count;

void bsc_note_result(int ok, const char *reason)
{
    pthread_mutex_lock(&g_stats_lock);
    unsigned total;
    if (ok) ++g_ok;
    else {
        ++g_fail;
        char key[96];
        snprintf(key, sizeof(key), "%s", reason && *reason ? reason : "?");
        for (char *p = key; *p; ++p)                 /* block numbers vary per shader: group by the message shape */
            if (*p >= '0' && *p <= '9') *p = 'N';
        unsigned i = 0;
        while (i < g_reason_count && strcmp(g_reasons[i].reason, key)) ++i;
        if (i == g_reason_count && g_reason_count < BSC_REASONS) snprintf(g_reasons[g_reason_count++].reason, 96, "%s", key);
        if (i < g_reason_count && ++g_reasons[i].n == 1)   /* the first shader with each reason is logged */
            fprintf(stderr, "[BSC] not translated (%s): %s\n",
                    bsc_mode() == BSC_MODE_STRICT ? "dropped" : "dxil-spirv fallback", reason ? reason : "?");
    }
    total = g_ok + g_fail;
    pthread_mutex_unlock(&g_stats_lock);
    if (total % 500 == 0) bsc_print_stats();
}

void bsc_print_stats(void)
{
    pthread_mutex_lock(&g_stats_lock);
    fprintf(stderr, "[BSC] shaders translated %u, not translated %u\n", g_ok, g_fail);
    for (unsigned i = 0; i < g_reason_count; ++i)
        fprintf(stderr, "[BSC]   %5u  %s\n", g_reasons[i].n, g_reasons[i].reason);
    pthread_mutex_unlock(&g_stats_lock);
}
