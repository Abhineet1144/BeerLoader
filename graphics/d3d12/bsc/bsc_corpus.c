/* Beer shader compiler: corpus tool (not part of the loader).
 *   bsc-corpus stats <dir|file>...   parse every .dxil, print failures and a histogram of DXIL ops / instructions */
#include "bsc_dxil.h"
#include "bsc_cfg.h"
#include "bsc.h"
#include <spirv-tools/libspirv.h>

#include <dirent.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static uint8_t *read_file(const char *path, size_t *size)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *d = malloc(n > 0 ? (size_t)n : 1);
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    *size = (size_t)n;
    return d;
}

static unsigned op_hist[512], op_shaders[512], inst_hist[BSC_I_COUNT], stage_hist[16], sm_hist[16];
static unsigned files, parsed, described;
static unsigned cfg_fail, cfg_blocks;
static unsigned with_loops, with_switch, multi_block;
static const char *op_example[512];

static void stats_file(const char *path)
{
    size_t size;
    uint8_t *data = read_file(path, &size);
    if (!data) return;
    ++files;
    const uint8_t *bc;
    size_t bc_size;
    uint32_t stage, maj, min;
    if (!bsc_dxil_find_program(data, size, &bc, &bc_size, &stage, &maj, &min)) {
        printf("FAIL %s: no DXIL program\n", path);
        free(data);
        return;
    }
    BscModule m;
    if (!bsc_module_parse(&m, bc, bc_size)) {
        printf("FAIL %s: %s\n", path, m.error);
        bsc_module_free(&m);
        free(data);
        return;
    }
    ++parsed;
    BscShaderInfo info;
    if (!bsc_dxil_describe(&m, stage, &info)) {
        printf("FAIL %s: describe: %s\n", path, m.error);
    } else {
        ++described;
        ++stage_hist[stage & 15];
        ++sm_hist[min & 15];
        const BscFunction *f = info.entry;
        unsigned char seen[512] = { 0 };
        int has_switch = 0, has_back = 0;
        for (uint32_t i = 0; i < f->inst_count; ++i) {
            const BscInst *in = &f->insts[i];
            ++inst_hist[in->op];
            if (in->op == BSC_I_SWITCH) has_switch = 1;
            if (in->op == BSC_I_BR)
                for (uint32_t k = 0; k < (in->count == 1 ? 1u : 2u); ++k) if (in->ops[k] <= in->block) has_back = 1;
            const int op = bsc_dxil_op(&m, f, in);
            if (op >= 0 && op < 512) {
                ++op_hist[op];
                if (!seen[op]) {
                    seen[op] = 1;
                    ++op_shaders[op];
                    if (!op_example[op]) {
                        const BscValue *c = bsc_value(&m, f, in->ops[0]);
                        op_example[op] = strdup(m.functions[c->inst].name);
                    }
                }
            }
        }
        {
            BscArena arena = { 0 };
            BscCfg cfg;
            if (!bsc_cfg_build(&cfg, &arena, &m, f)) { ++cfg_fail; printf("CFG %s: %s\n", path, cfg.error); }
            else cfg_blocks += cfg.order_count;
            bsc_cfg_free(&cfg);
            bsc_arena_free(&arena);
        }
        with_loops += has_back;
        with_switch += has_switch;
        multi_block += f->block_count > 1;
    }
    bsc_module_free(&m);
    free(data);
}

static void walk(const char *path)
{
    struct stat st;
    if (stat(path, &st)) return;
    if (!S_ISDIR(st.st_mode)) { stats_file(path); return; }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 5, ".dxil")) continue;
        char p[4096];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        stats_file(p);
    }
    closedir(d);
}

/* ---- emit mode: translate with a synthetic root signature and validate ---- */
static unsigned emit_ok, emit_fail, val_fail;
static spv_context spv_ctx, spv_ctx14;   /* SPIR-V 1.3 / 1.4 (mesh shaders) */
static const char *dump_dir;
static struct { char reason[96]; unsigned n; char example[256]; } reasons[256];
static unsigned reason_count;

static void count_reason(const char *r, const char *path)
{
    if (getenv("BSC_LIST")) printf("FAIL %s: %s\n", path, r);   /* one line per failing file */
    char key[96];
    snprintf(key, sizeof(key), "%s", r);
    if (!getenv("BSC_RAW_REASONS")) for (char *c = key; *c; ++c) if (*c >= '0' && *c <= '9') *c = 'N';
    for (unsigned i = 0; i < reason_count; ++i)
        if (!strcmp(reasons[i].reason, key)) { ++reasons[i].n; return; }
    if (reason_count < 256) {
        snprintf(reasons[reason_count].reason, 96, "%s", key);
        snprintf(reasons[reason_count].example, 256, "%s", path);
        reasons[reason_count++].n = 1;
    }
}

static void synth_layout(const BscShaderInfo *info, BeerD3D12RootLayout *rl, BeerD3D12RootRange *ranges)
{
    memset(rl, 0, sizeof(*rl));
    uint32_t words = 0, desc = 0, nr = 0;
    /* root CBVs for b0/b1 of space 0, one table per class with an unbounded range per space */
    for (uint32_t i = 0; i < info->res_count; ++i) {
        const BscResource *r = &info->res[i];
        if (r->cls != BSC_RES_CBV || r->space || r->lower > 1 || r->size != 1) continue;
        int dup = 0;
        for (uint32_t k = 0; k < rl->param_count; ++k) if (rl->params[k].shader_register == r->lower && rl->params[k].type == BEER_ROOT_CBV) dup = 1;
        if (dup) continue;
        BeerD3D12RootParam *p = &rl->params[rl->param_count++];
        p->type = BEER_ROOT_CBV; p->shader_register = r->lower; p->space = 0; p->push_index = desc++;
    }
    for (uint32_t cls = 0; cls < 4; ++cls) {
        BeerD3D12RootParam *p = &rl->params[rl->param_count];
        p->type = BEER_ROOT_TABLE;
        p->ranges = &ranges[nr];
        for (uint32_t i = 0; i < info->res_count; ++i) {
            const BscResource *r = &info->res[i];
            const uint32_t c = r->cls == BSC_RES_SRV ? 0 : r->cls == BSC_RES_UAV ? 1 : r->cls == BSC_RES_CBV ? 2 : 3;
            if (c != cls) continue;
            int dup = 0;
            for (uint32_t k = 0; k < p->range_count; ++k) if (p->ranges[k].space == r->space) dup = 1;
            if (dup || nr >= 64) continue;
            ranges[nr++] = (BeerD3D12RootRange){ c, UINT32_MAX, 0, r->space, 0 };
            ++p->range_count;
        }
        if (p->range_count) { p->push_index = words++; ++rl->param_count; }
    }
    rl->zero_word = words++;
    rl->descriptor_count = desc;
    rl->word_count = words;
    rl->heap_model = BEER_HEAP_MODEL_MUTABLE;
    rl->ssbo_heap = 4;
    rl->ssbo_alignment = 16;
    rl->hash = 1;
}

/* <name>.rs.layout next to <name>.rs.dxil (written by BEER_DUMP_SHADERS): the game's real root layout */
static int load_layout(const char *dxil_path, BeerD3D12RootLayout *rl, BeerD3D12RootRange *ranges, uint32_t max_ranges)
{
    char p[4096];
    const size_t n = strlen(dxil_path);
    if (n < 5 || n + 8 > sizeof(p)) return 0;
    memcpy(p, dxil_path, n - 5);
    strcpy(p + n - 5, ".layout");
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    memset(rl, 0, sizeof(*rl));
    unsigned v, nr = 0;
    int ok = fscanf(f, "beer-root-layout %u", &v) == 1 &&
             fscanf(f, " heap_model %u accel_in_heap %u ssbo_heap %u ssbo_alignment %u cbv_push_set %u", &rl->heap_model,
                    &rl->accel_in_heap, &rl->ssbo_heap, &rl->ssbo_alignment, &rl->cbv_push_set) == 5 &&
             fscanf(f, " descriptor_count %u word_count %u zero_word %u", &rl->descriptor_count, &rl->word_count,
                    &rl->zero_word) == 3 &&
             fscanf(f, " static %u", &rl->static_count) == 1 && rl->static_count <= 64;
    for (uint32_t i = 0; ok && i < rl->static_count; ++i)
        ok = fscanf(f, " %u %u", &rl->static_register[i], &rl->static_space[i]) == 2;
    ok = ok && fscanf(f, " params %u", &rl->param_count) == 1 && rl->param_count <= 64;
    for (uint32_t i = 0; ok && i < rl->param_count; ++i) {
        BeerD3D12RootParam *q = &rl->params[i];
        ok = fscanf(f, " %u %u %u %u %u %u %u", &q->type, &q->visibility, &q->shader_register, &q->space,
                    &q->dword_count, &q->push_index, &q->range_count) == 7 && nr + q->range_count <= max_ranges;
        q->ranges = &ranges[nr];
        for (uint32_t r = 0; ok && r < q->range_count; ++r, ++nr)
            ok = fscanf(f, " %u %u %u %u %u", &ranges[nr].type, &ranges[nr].count, &ranges[nr].base_register,
                        &ranges[nr].space, &ranges[nr].offset) == 5;
    }
    if (ok && fscanf(f, " sampler_table_set %u", &rl->sampler_table_set) != 1) rl->sampler_table_set = 0;   /* optional last line */
    fclose(f);
    if (getenv("BSC_SAMPLER_SET")) rl->sampler_table_set = (uint32_t)atoi(getenv("BSC_SAMPLER_SET"));   /* as with BEER_BD12_SAMPLER_SETS=1 */
    rl->hash = 1;
    return ok;
}

static unsigned real_layouts;

static void emit_file(const char *path)
{
    size_t size;
    uint8_t *data = read_file(path, &size);
    if (!data) return;
    const uint8_t *bc; size_t bc_size; uint32_t stage, maj, min;
    BscModule m;
    BscShaderInfo info;
    if (!bsc_dxil_find_program(data, size, &bc, &bc_size, &stage, &maj, &min) || !bsc_module_parse(&m, bc, bc_size)) {
        free(data); return;
    }
    if (!bsc_dxil_describe(&m, stage, &info)) { bsc_module_free(&m); free(data); return; }
    BeerD3D12RootLayout rl;
    static BeerD3D12RootRange ranges[1024];
    if (load_layout(path, &rl, ranges, 1024)) ++real_layouts;
    else synth_layout(&info, &rl, ranges);
    bsc_module_free(&m);
    BeerD3D12TranslatedShader out;
    memset(&out, 0, sizeof(out));
    char err[256];
    static uint8_t *link_ms; static size_t link_ms_size; static int link_loaded;
    if (!link_loaded) {   /* BSC_LINK_MS=<mesh shader container>: translate as that mesh pipeline's pixel shader */
        link_loaded = 1;
        const char *lm = getenv("BSC_LINK_MS");
        FILE *lf = lm && *lm ? fopen(lm, "rb") : NULL;
        if (lf) {
            fseek(lf, 0, SEEK_END); link_ms_size = (size_t)ftell(lf); fseek(lf, 0, SEEK_SET);
            link_ms = malloc(link_ms_size);
            if (!link_ms || fread(link_ms, 1, link_ms_size, lf) != link_ms_size) { free(link_ms); link_ms = NULL; }
            fclose(lf);
        }
    }
    if (!(link_ms ? bsc_translate_rs_linked(data, size, &rl, link_ms, link_ms_size, &out, err, sizeof(err))
                  : bsc_translate_rs(data, size, &rl, &out, err, sizeof(err)))) {
        ++emit_fail;
        count_reason(err, path);
        free(data);
        return;
    }
    ++emit_ok;
    spv_diagnostic diag = NULL;
    spv_const_binary_t bin = { (const uint32_t *)out.spirv, out.spirv_size / 4 };
    spv_validator_options opts = spvValidatorOptionsCreate();
    if (spvValidateWithOptions(bin.wordCount > 1 && bin.code[1] >= 0x00010400 ? spv_ctx14 : spv_ctx, opts, &bin, &diag) != SPV_SUCCESS) {
        ++val_fail;
        char key[96];
        snprintf(key, sizeof(key), "VAL %s", diag && diag->error ? diag->error : "?");
        char *nl = strchr(key, '\n'); if (nl) *nl = 0;
        count_reason(key, path);
        if (getenv("BSC_VERBOSE")) printf("VAL %s: %s\n", path, diag && diag->error ? diag->error : "?");
    }
    if (dump_dir) {
        char p[4096];
        const char *base = strrchr(path, '/');
        snprintf(p, sizeof(p), "%s/%s.bsc.spv", dump_dir, base ? base + 1 : path);
        FILE *f = fopen(p, "wb");
        if (f) { fwrite(out.spirv, 1, out.spirv_size, f); fclose(f); }
    }
    spvValidatorOptionsDestroy(opts);
    spvDiagnosticDestroy(diag);
    free(out.spirv);
    free(data);
}

static sigjmp_buf watchdog_jmp;
static void watchdog(int sig) { (void)sig; siglongjmp(watchdog_jmp, 1); }

/* emit_file with a 10 s watchdog (a hang in the translator is reported as a failure; its memory leaks) */
static void emit_file_guarded(const char *path)
{
    signal(SIGALRM, watchdog);
    if (sigsetjmp(watchdog_jmp, 1)) {
        ++emit_fail;
        count_reason("TIMEOUT", path);
        return;
    }
    alarm(getenv("BSC_TIMEOUT") ? (unsigned)atoi(getenv("BSC_TIMEOUT")) : 10);
    emit_file(path);
    alarm(0);
}

static void walk_emit(const char *path)
{
    struct stat st;
    if (stat(path, &st)) return;
    if (!S_ISDIR(st.st_mode)) { emit_file_guarded(path); return; }
    DIR *d = opendir(path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        const size_t n = strlen(e->d_name);
        if (n < 5 || strcmp(e->d_name + n - 5, ".dxil")) continue;
        char p[4096];
        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);
        emit_file_guarded(p);
    }
    closedir(d);
}

static int cmp_reason(const void *a, const void *b)
{
    const unsigned x = ((const typeof(reasons[0]) *)a)->n, y = ((const typeof(reasons[0]) *)b)->n;
    return x < y ? 1 : x > y ? -1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "emit")) {
        spv_ctx = spvContextCreate(SPV_ENV_VULKAN_1_1);
        spv_ctx14 = spvContextCreate(SPV_ENV_VULKAN_1_1_SPIRV_1_4);
        dump_dir = getenv("BSC_DUMP");
        for (int i = 2; i < argc; ++i) walk_emit(argv[i]);
        printf("translated %u, unsupported %u, validation failures %u (real root layouts %u)\n", emit_ok, emit_fail,
               val_fail, real_layouts);
        qsort(reasons, reason_count, sizeof(reasons[0]), cmp_reason);
        for (unsigned i = 0; i < reason_count && i < 60; ++i)
            printf("  %5u  %-90s %s\n", reasons[i].n, reasons[i].reason, reasons[i].example);
        return 0;
    }
    if (argc < 3 || strcmp(argv[1], "stats")) {
        fprintf(stderr, "usage: %s stats <dir|file>...\n", argv[0]);
        return 2;
    }
    for (int i = 2; i < argc; ++i) walk(argv[i]);
    printf("files %u, parsed %u, described %u; multi-block %u, loops %u, switch %u\n", files, parsed, described,
           multi_block, with_loops, with_switch);
    printf("cfg failures %u, emitted blocks %u\n", cfg_fail, cfg_blocks);
    static const char *stages[16] = { "ps", "vs", "gs", "hs", "ds", "cs", "lib", "", "", "", "", "", "", "ms", "as", "" };
    for (int i = 0; i < 16; ++i) if (stage_hist[i]) printf("  stage %s: %u\n", stages[i], stage_hist[i]);
    for (int i = 0; i < 16; ++i) if (sm_hist[i]) printf("  SM 6.%d: %u\n", i, sm_hist[i]);
    static const char *insts[BSC_I_COUNT] = { "binop", "cast", "extractelt", "insertelt", "shufflevec", "cmp", "ret",
        "br", "switch", "unreachable", "phi", "alloca", "load", "store", "extractval", "insertval", "select", "gep",
        "call", "atomicrmw", "cmpxchg", "fence" };
    for (int i = 0; i < BSC_I_COUNT; ++i) if (inst_hist[i]) printf("  inst %-12s %u\n", insts[i], inst_hist[i]);
    for (int i = 0; i < 512; ++i)
        if (op_hist[i]) printf("  op %3d %-40s calls %7u shaders %5u\n", i, op_example[i], op_hist[i], op_shaders[i]);
    return 0;
}
