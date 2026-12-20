#define _GNU_SOURCE
#include "win32_bcrypt.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SUCCESS 0u
#define INVALID_HANDLE 0xc0000008u
#define INVALID_PARAMETER 0xc000000du
#define BUFFER_TOO_SMALL 0xc0000023u
#define SENTINEL 0xa5a5a5a5u
#define CHECK(test) do { if (!(test)) { \
    fprintf(stdout, "FAIL: %s (%d)\n", #test, __LINE__); exit(1); \
} } while (0)

static const uint16_t p256[] = {'E','C','D','S','A','_','P','2','5','6',0};
static const uint16_t public_blob[] = {'E','C','C','P','U','B','L','I','C','B','L','O','B',0};

typedef struct {
    uint64_t key;
    const void *padding;
    const uint8_t *hash;
    uint32_t hash_size;
    int output_requested;
    uint32_t output_size;
    uint32_t *result;
    uint32_t flags;
    uint64_t status;
    int result_written;
} Case;

static void check_case(const Case *c, int trace_on, uint32_t *length)
{
    uint8_t output[80], before[80];
    memset(output, 0xa5, sizeof(output));
    memcpy(before, output, sizeof(output));
    *length = SENTINEL;
    FILE *capture = tmpfile();
    CHECK(capture != NULL);
    CHECK(fflush(stderr) == 0);
    int saved_stderr = dup(STDERR_FILENO);
    CHECK(saved_stderr >= 0);
    CHECK(dup2(fileno(capture), STDERR_FILENO) == STDERR_FILENO);
    uint64_t status = beer_BCryptSignHash(c->key, c->padding, c->hash, c->hash_size,
                                        c->output_requested ? output : NULL,
                                        c->output_size, c->result, c->flags);
    CHECK(fflush(stderr) == 0);
    CHECK(dup2(saved_stderr, STDERR_FILENO) == STDERR_FILENO);
    CHECK(close(saved_stderr) == 0);
    CHECK(status == c->status);
    CHECK(*length == (c->result_written ? 64u : SENTINEL));
    if (status == SUCCESS && c->output_requested) {
        CHECK(beer_BCryptVerifySignature(c->key, c->padding, c->hash, c->hash_size,
                                        output, 64, c->flags) == SUCCESS);
        CHECK(memcmp(output + 64, before + 64, sizeof(output) - 64) == 0);
    } else {
        CHECK(memcmp(output, before, sizeof(output)) == 0);
    }

    /* Exact whole-stream comparison excludes any extra fields, pointers,
     * raw/hex hash or signature bytes, key data, or environment strings. */
    char expected[256] = {0}, actual[512];
    if (trace_on) {
        int n = snprintf(expected, sizeof(expected),
                         "[BCRYPT] BCryptSignHash hash_size=%u output_size=%u flags=0x%08x padding_present=%d output_requested=%d status=0x%08x",
                         c->hash_size, c->output_size, c->flags, c->padding != NULL,
                         c->output_requested, (uint32_t)c->status);
        CHECK(n > 0 && (size_t)n < sizeof(expected));
        if (c->result_written)
            CHECK(snprintf(expected + n, sizeof(expected) - (size_t)n,
                           " produced_length=64\n") > 0);
        else
            CHECK(snprintf(expected + n, sizeof(expected) - (size_t)n, "\n") > 0);
    }
    rewind(capture);
    size_t got = fread(actual, 1, sizeof(actual), capture);
    CHECK(!ferror(capture));
    CHECK(got == strlen(expected));
    CHECK(memcmp(actual, expected, got) == 0);
    CHECK(fclose(capture) == 0);
}

static void run_suite(const char *mode)
{
    if (mode) CHECK(setenv("BEER_BCRYPT_SIGN_TRACE", mode, 1) == 0);
    else CHECK(unsetenv("BEER_BCRYPT_SIGN_TRACE") == 0);
    const int trace_on = mode && !strcmp(mode, "1");
    uint64_t algorithm = 0, key = 0, unfinished = 0, public_key = 0;
    CHECK(beer_BCryptOpenAlgorithmProvider(&algorithm, p256, NULL, 0) == SUCCESS);
    CHECK(beer_BCryptGenerateKeyPair(algorithm, &key, 256, 0) == SUCCESS);
    CHECK(beer_BCryptGenerateKeyPair(algorithm, &unfinished, 256, 0) == SUCCESS);
    CHECK(beer_BCryptFinalizeKeyPair(key, 0) == SUCCESS);
    uint8_t blob[72];
    uint32_t length = 0;
    CHECK(beer_BCryptExportKey(key, 0, public_blob, blob, sizeof(blob), &length, 0) == SUCCESS);
    CHECK(length == sizeof(blob));
    CHECK(beer_BCryptImportKeyPair(algorithm, 0, public_blob, &public_key, blob, sizeof(blob), 0) == SUCCESS);

    long page_size = sysconf(_SC_PAGESIZE);
    CHECK(page_size > 0);
    void *guard = mmap(NULL, (size_t)page_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(guard != MAP_FAILED);
    /* Synthetic digest only; no message, credentials, external data or I/O. */
    uint8_t hash[32];
    for (size_t i = 0; i < sizeof(hash); ++i) hash[i] = (uint8_t)(0xd0u + i);
    const Case cases[] = {
        {key, NULL, hash, 32, 0, 0, &length, 0, SUCCESS, 1},
        {key, guard, hash, 17, 0, 987, &length, 0x80000008u, SUCCESS, 1},
        {key, NULL, hash, 32, 1, 64, &length, 0, SUCCESS, 1},
        {key, guard, hash, 32, 1, 80, &length, 0x80000008u, SUCCESS, 1},
        {key, NULL, hash, 32, 1, 63, &length, 0, BUFFER_TOO_SMALL, 1},
        {0, NULL, hash, 32, 1, 64, &length, 0, INVALID_HANDLE, 0},
        {0, guard, guard, 32, 1, 64, guard, 0, INVALID_HANDLE, 0},
        {0x81, NULL, hash, 32, 0, 0, guard, 0, INVALID_HANDLE, 0},
        {unfinished, NULL, hash, 32, 1, 64, guard, 0, INVALID_HANDLE, 0},
        {algorithm, NULL, hash, 32, 1, 64, guard, 0, INVALID_HANDLE, 0},
        {key, NULL, NULL, 32, 1, 64, &length, 0, INVALID_PARAMETER, 0},
        {key, NULL, NULL, 32, 1, 64, guard, 0, INVALID_PARAMETER, 0},
        {key, NULL, guard, 0, 1, 64, guard, 0, INVALID_PARAMETER, 0},
        {key, NULL, hash, 32, 1, 64, NULL, 0, INVALID_PARAMETER, 0},
        {public_key, NULL, hash, 32, 1, 64, &length, 0, INVALID_PARAMETER, 1},
        {public_key, NULL, hash, 32, 0, 0, &length, 0, SUCCESS, 1},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        check_case(&cases[i], trace_on, &length);
    CHECK(munmap(guard, (size_t)page_size) == 0);
    CHECK(beer_BCryptDestroyKey(public_key) == SUCCESS);
    CHECK(beer_BCryptDestroyKey(unfinished) == SUCCESS);
    CHECK(beer_BCryptDestroyKey(key) == SUCCESS);
    CHECK(beer_BCryptCloseAlgorithmProvider(algorithm, 0) == SUCCESS);
}

int main(void)
{
    /* Fresh processes also exercise production's optional cached getenv shim. */
    const char *modes[] = {NULL, "", "0", "1", "true", "01", "1_DO_NOT_LOG_THIS_INPUT"};
    for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            run_suite(modes[i]);
            exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    puts("PASS: bcrypt sign trace (7 modes x 16 cases, offline P-256, exact metadata-only stderr, guarded untouched results)");
    return 0;
}