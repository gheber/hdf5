/* Exchange valid MCPL buffers and native map files between separate library processes. */
#include <stdbool.h>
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

static size_t
write_plist(hid_t p, const char *path)
{
    size_t n = 0, used;
    void  *buf;
    FILE  *stream;

    CHECK(H5Pencode2(p, NULL, &n, H5P_DEFAULT) >= 0 && n > 0);
    CHECK((buf = malloc(n)) != NULL);
    used = n;
    CHECK(H5Pencode2(p, buf, &used, H5P_DEFAULT) >= 0 && used == n);
    CHECK((stream = fopen(path, "wbx")) != NULL);
    CHECK(fwrite(buf, 1, n, stream) == n && fclose(stream) == 0);
    free(buf);
    return n;
}

static void
encode(const char *path, const char *setting, bool phased)
{
    hid_t p = H5Pcreate(H5P_MAP_CREATE);
    CHECK(p >= 0);
    if (phased)
        CHECK(H5Pset_attr_phase_change(p, 12, 7) >= 0); /* An inherited, non-default property. */
    if (strcmp(setting, "untouched")) {
#ifdef WITH_HEAP_OPTION
        if (!strcmp(setting, "reset")) {
            CHECK(H5Pset_map_heap_block_size(p, 8192) >= 0);
            CHECK(H5Pset_map_heap_block_size(p, 65536) >= 0);
        }
        else {
            CHECK(!strcmp(setting, "8192") || !strcmp(setting, "16384") || !strcmp(setting, "32768") ||
                  !strcmp(setting, "65536"));
            CHECK(H5Pset_map_heap_block_size(p, (size_t)strtoul(setting, NULL, 10)) >= 0);
        }
#else
        CHECK(0); /* Baseline has no setter. */
#endif
    }
    printf("encoded %zu bytes (%s)\n", write_plist(p, path), setting);
    CHECK(H5Pclose(p) >= 0);
}

static hid_t
read_plist(const char *path)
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
    return p;
}

static int
decode(const char *path, bool phased)
{
    hid_t p = read_plist(path);
    if (p < 0)
        return 2; /* The runner checks the library's error stack for the reason. */
    CHECK(H5Pisa_class(p, H5P_MAP_CREATE) > 0);
    if (phased) {
        unsigned max_compact, min_dense;
        CHECK(H5Pget_attr_phase_change(p, &max_compact, &min_dense) >= 0 && max_compact == 12 &&
              min_dense == 7);
    }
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
cap(hid_t plist)
{
    size_t bytes = 0;
    CHECK(H5Pget_map_heap_block_size(plist, &bytes) >= 0);
    return bytes;
}

static size_t
create_and_read_cap(hid_t f, const char *name, hid_t mcpl, bool anon)
{
    hid_t m, actual;
    if (anon) {
        m = H5Mcreate_anon(f, H5T_NATIVE_INT, H5T_NATIVE_INT, mcpl, H5P_DEFAULT);
        CHECK(m >= 0 && H5Olink(m, f, name, H5P_DEFAULT, H5P_DEFAULT) >= 0);
    }
    else
        m = H5Mcreate(f, name, H5T_NATIVE_INT, H5T_NATIVE_INT, H5P_DEFAULT, mcpl, H5P_DEFAULT);
    CHECK(m >= 0 && (actual = H5Mget_create_plist(m)) >= 0);
    size_t bytes = cap(actual);
    CHECK(H5Pclose(actual) >= 0 && H5Mclose(m) >= 0);
    return bytes;
}

/* Keep the historical review replay separate: it deliberately observes, rather than requires,
 * the outcome of the generic write. No library defaults are shared across probe processes. */
static void
defaults(const char *path)
{
    hid_t  p = latest_fapl(), f = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, p);
    hid_t  own   = H5Pcreate(H5P_MAP_CREATE);
    size_t small = 8192;
    herr_t typed, generic;

    CHECK(f >= 0 && own >= 0 && H5Pset_map_heap_block_size(own, small) >= 0);
    printf("explicit=%zu\n", create_and_read_cap(f, "own", own, false));
    H5E_BEGIN_TRY
    {
        typed = H5Pset_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, small);
    }
    H5E_END_TRY
    printf("typed_default_rc=%d implicit_before_generic=%zu\n", (int)typed,
           create_and_read_cap(f, "before", H5P_DEFAULT, false));
    H5E_BEGIN_TRY
    {
        generic = H5Pset(H5P_MAP_CREATE_DEFAULT, MAP_HEAP_OPTION_NAME, &small);
    }
    H5E_END_TRY
    printf("generic_default_rc=%d implicit_after_generic=%zu\n", (int)generic,
           create_and_read_cap(f, "m", H5P_DEFAULT, false));
    CHECK(H5Pclose(own) >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
}

/* The file is also opened by the independent, baseline-only heap-header inspector. */
static void
isolation(const char *path, const char *opt_in, const char *builtin_out)
{
    hid_t  p = latest_fapl(), f = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, p);
    hid_t  own   = H5Pcreate(H5P_MAP_CREATE), copy, fresh, from_builtin, decoded;
    size_t small = 8192, medium = 16384, raw = 0;
    herr_t typed, generic, removed, replaced;

    CHECK(f >= 0 && own >= 0 && cap(own) == 65536);
    CHECK(H5Pset_map_heap_block_size(own, small) >= 0);
    CHECK((copy = H5Pcopy(own)) >= 0 && cap(copy) == small);
    CHECK(H5Pset(copy, MAP_HEAP_OPTION_NAME, &medium) >= 0 && cap(own) == small);
    H5E_BEGIN_TRY
    {
        typed    = H5Pset_map_heap_block_size(H5P_MAP_CREATE_DEFAULT, small);
        generic  = H5Pset(H5P_MAP_CREATE_DEFAULT, MAP_HEAP_OPTION_NAME, &small);
        removed  = H5Premove(H5P_MAP_CREATE_DEFAULT, MAP_HEAP_OPTION_NAME);
        replaced = H5Pcopy_prop(H5P_MAP_CREATE_DEFAULT, own, MAP_HEAP_OPTION_NAME);
    }
    H5E_END_TRY
    CHECK(typed < 0 && generic < 0 && removed < 0 && replaced < 0);
    CHECK(H5Pget(H5P_MAP_CREATE_DEFAULT, MAP_HEAP_OPTION_NAME, &raw) >= 0 && raw == 65536);
    CHECK(cap(H5P_MAP_CREATE_DEFAULT) == 65536);
    write_plist(H5P_MAP_CREATE_DEFAULT, builtin_out);
    CHECK((decoded = read_plist(opt_in)) >= 0 && cap(decoded) == small);
    CHECK((fresh = H5Pcreate(H5P_MAP_CREATE)) >= 0 && cap(fresh) == 65536);
    CHECK((from_builtin = H5Pcopy(H5P_MAP_CREATE_DEFAULT)) >= 0 && cap(from_builtin) == 65536);
    CHECK(H5Pset_map_heap_block_size(from_builtin, 32768) >= 0);

    const struct {
        const char *name;
        hid_t       mcpl;
        bool        anon;
        size_t      expected;
    } maps[] = {{"default", H5P_DEFAULT, false, 65536},
                {"builtin", H5P_MAP_CREATE_DEFAULT, false, 65536},
                {"anon_default", H5P_DEFAULT, true, 65536},
                {"anon_builtin", H5P_MAP_CREATE_DEFAULT, true, 65536},
                {"fresh", fresh, false, 65536},
                {"m", decoded, false, 8192},
                {"anon_own", own, true, 8192},
                {"copy", copy, false, 16384},
                {"copy_of_builtin", from_builtin, false, 32768}};
    for (size_t i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
        size_t bytes = create_and_read_cap(f, maps[i].name, maps[i].mcpl, maps[i].anon);
        CHECK(bytes == maps[i].expected);
        printf("%s=%zu\n", maps[i].name, bytes);
    }
    CHECK(H5Pclose(decoded) >= 0 && H5Pclose(from_builtin) >= 0 && H5Pclose(fresh) >= 0);
    CHECK(H5Pclose(copy) >= 0 && H5Pclose(own) >= 0);
    CHECK(H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
}

static void
encode_map(const char *file, const char *name, const char *path)
{
    hid_t p = latest_fapl(), f = H5Fopen(file, H5F_ACC_RDONLY, p), m, actual;
    CHECK(f >= 0 && (m = H5Mopen(f, name, H5P_DEFAULT)) >= 0 && (actual = H5Mget_create_plist(m)) >= 0);
    write_plist(actual, path);
    CHECK(H5Pclose(actual) >= 0 && H5Mclose(m) >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
}
#endif

int
main(int argc, char **argv)
{
    int status = 0;
    CHECK(H5open() >= 0);
    if ((argc == 4 || (argc == 5 && !strcmp(argv[4], "phased"))) && !strcmp(argv[1], "encode"))
        encode(argv[2], argv[3], argc == 5);
    else if ((argc == 3 || (argc == 4 && !strcmp(argv[3], "phased"))) && !strcmp(argv[1], "decode"))
        status = decode(argv[2], argc == 4);
    else if (argc == 4 && !strcmp(argv[1], "copy"))
        copy_map(argv[2], argv[3]);
#ifdef WITH_HEAP_OPTION
    else if (argc == 3 && !strcmp(argv[1], "defaults"))
        defaults(argv[2]);
    else if (argc == 5 && !strcmp(argv[1], "isolation"))
        isolation(argv[2], argv[3], argv[4]);
    else if (argc == 5 && !strcmp(argv[1], "encode-map"))
        encode_map(argv[2], argv[3], argv[4]);
#endif
    else
        CHECK(0);
    CHECK(H5close() >= 0);
    return status;
}
