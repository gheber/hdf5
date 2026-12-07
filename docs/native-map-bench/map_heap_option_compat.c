/* Diagnostic for the retained native map libraries. Compile once against the baseline and once
 * with -DWITH_HEAP_OPTION against the corrected prototype. All files are disposable test output.
 * Decode only the valid property lists emitted by this probe; no file corruption is involved.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hdf5.h"
#ifdef WITH_HEAP_OPTION
#include "map_heap_option.h"
#endif

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "check failed: %s\n", #expr);                                                    \
            exit(EXIT_FAILURE);                                                                              \
        }                                                                                                    \
    } while (0)

static void
encode(const char *path, const char *setting)
{
    hid_t  p = H5Pcreate(H5P_MAP_CREATE);
    size_t n = 0;
    void  *buf;
    FILE  *stream;

    CHECK(p >= 0);
    if (strcmp(setting, "untouched")) {
#ifdef WITH_HEAP_OPTION
        CHECK(!strcmp(setting, "8192") || !strcmp(setting, "65536"));
        CHECK(H5Pset_map_heap_block_size(p, (size_t)strtoul(setting, NULL, 10)) >= 0);
#else
        CHECK(0); /* Baseline has no setter. */
#endif
    }
    CHECK(H5Pencode2(p, NULL, &n, H5P_DEFAULT) >= 0 && n > 0);
    CHECK((buf = malloc(n)) != NULL);
    CHECK(H5Pencode2(p, buf, &n, H5P_DEFAULT) >= 0);
    CHECK((stream = fopen(path, "wbx")) != NULL);
    CHECK(fwrite(buf, 1, n, stream) == n && fclose(stream) == 0);
    printf("encoded %zu bytes (%s)\n", n, setting);
    free(buf);
    CHECK(H5Pclose(p) >= 0);
}

static int
decode(const char *path)
{
    FILE *stream = fopen(path, "rb");
    long  n;
    void *buf;
    hid_t p;

    CHECK(stream && fseek(stream, 0, SEEK_END) == 0 && (n = ftell(stream)) > 0);
    rewind(stream);
    CHECK((buf = malloc((size_t)n)) != NULL);
    CHECK(fread(buf, 1, (size_t)n, stream) == (size_t)n && fclose(stream) == 0);
    p = H5Pdecode(buf);
    free(buf);
    if (p < 0)
        return 2; /* Keep the HDF5 error stack in stderr so we can check the reason. */
    CHECK(H5Pisa_class(p, H5P_MAP_CREATE) > 0);
#ifdef WITH_HEAP_OPTION
    size_t bytes = 0;
    CHECK(H5Pget_map_heap_block_size(p, &bytes) >= 0);
    printf("decoded MCPL cap=%zu\n", bytes);
#else
    puts("decoded MCPL");
#endif
    CHECK(H5Pclose(p) >= 0);
    return 0;
}

static hid_t
latest_fapl(void)
{
    hid_t p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(p >= 0 && H5Pset_fapl_sec2(p) >= 0);
    CHECK(H5Pset_libver_bounds(p, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST) >= 0);
    return p;
}

static void
copy_map(const char *src, const char *dst)
{
    hid_t p = latest_fapl(), from = H5Fopen(src, H5F_ACC_RDONLY, p);
    hid_t to = H5Fcreate(dst, H5F_ACC_EXCL, H5P_DEFAULT, p);
    CHECK(from >= 0 && to >= 0 && H5Ocopy(from, "m", to, "m", H5P_DEFAULT, H5P_DEFAULT) >= 0);
    CHECK(H5Fclose(to) >= 0 && H5Fclose(from) >= 0 && H5Pclose(p) >= 0);
}

#ifdef WITH_HEAP_OPTION
static size_t
create_and_read_cap(hid_t f, const char *name, hid_t mcpl)
{
    hid_t  m = H5Mcreate(f, name, H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT);
    hid_t  actual;
    size_t bytes = 0;
    CHECK(m >= 0 && (actual = H5Mget_create_plist(m)) >= 0);
    CHECK(H5Pget_map_heap_block_size(actual, &bytes) >= 0);
    CHECK(H5Pclose(actual) >= 0 && H5Mclose(m) >= 0);
    return bytes;
}

/* Run in a separate process. The raw property call is a diagnostic, not supported usage. */
static void
defaults(const char *path)
{
    hid_t  p = latest_fapl(), f = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, p);
    hid_t  own   = H5Pcreate(H5P_MAP_CREATE);
    size_t small = 8192;
    herr_t typed, generic;

    CHECK(f >= 0 && own >= 0 && H5Pset_map_heap_block_size(own, small) >= 0);
    printf("explicit=%zu\n", create_and_read_cap(f, "own", own));
    H5E_BEGIN_TRY
    {
        typed = H5Pset_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, small);
    }
    H5E_END_TRY
    printf("typed_default_rc=%d implicit_before_generic=%zu\n", (int)typed,
           create_and_read_cap(f, "before", H5P_DEFAULT));
    H5E_BEGIN_TRY
    {
        generic = H5Pset(H5P_MAP_CREATE_DEFAULT, MAP_HEAP_OPTION_NAME, &small);
    }
    H5E_END_TRY
    /* The independent inspector opens 'm' read-only in a fresh process. */
    printf("generic_default_rc=%d implicit_after_generic=%zu\n", (int)generic,
           create_and_read_cap(f, "m", H5P_DEFAULT));
    CHECK(H5Pclose(own) >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
}
#endif

int
main(int argc, char **argv)
{
    int status = 0;
    CHECK(H5open() >= 0);
    if (argc == 4 && !strcmp(argv[1], "encode"))
        encode(argv[2], argv[3]);
    else if (argc == 3 && !strcmp(argv[1], "decode"))
        status = decode(argv[2]);
    else if (argc == 4 && !strcmp(argv[1], "copy"))
        copy_map(argv[2], argv[3]);
#ifdef WITH_HEAP_OPTION
    else if (argc == 3 && !strcmp(argv[1], "defaults"))
        defaults(argv[2]);
#endif
    else
        CHECK(0);
    CHECK(H5close() >= 0);
    return status;
}
