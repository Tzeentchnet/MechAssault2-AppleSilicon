/* Shared by the fuzz harnesses: the libFuzzer entry point, and with FUZZ_REPLAY a main() that runs each file named
 * on the command line once (the regression run). A harness defines fuzz_one(data, size). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <process.h>

#ifdef __cplusplus
#define FUZZ_EXTERN extern "C"
#else
#define FUZZ_EXTERN
#endif

static int fuzz_one(const uint8_t *data, size_t size);

FUZZ_EXTERN int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    fuzz_one(data, size);
    return 0;
}

/* A per-process scratch file for loaders that only read from a path. */
static const char *fuzz_temp_path(const char *suffix)
{
    static char path[512];
    const char *dir = getenv("FUZZ_TEMP");
    snprintf(path, sizeof path, "%s\\fuzz_%lu%s", dir && *dir ? dir : ".", (unsigned long)_getpid(), suffix);
    return path;
}

#ifdef FUZZ_REPLAY
int main(int argc, char **argv)
{
    int ran = 0;
    for (int i = 1; i < argc; i++) {
        FILE *f = fopen(argv[i], "rb");
        if (!f) { fprintf(stderr, "cannot open %s\n", argv[i]); return 2; }
        fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        uint8_t *buf = (uint8_t *)malloc(n > 0 ? (size_t)n : 1);
        if (!buf || (n > 0 && fread(buf, 1, (size_t)n, f) != (size_t)n)) { fclose(f); return 2; }
        fclose(f);
        LLVMFuzzerTestOneInput(buf, (size_t)n);
        free(buf);
        ran++;
    }
    if (!ran) LLVMFuzzerTestOneInput((const uint8_t *)"", 0);   /* builds and runs with no inputs */
    printf("ok %d inputs\n", ran);
    return 0;
}
#endif
