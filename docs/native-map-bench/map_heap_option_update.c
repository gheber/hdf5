/* Update-cost helper for the isolated map heap block experiment.
 *
 *   map_heap_option_update update COPY ENTRIES UPDATES MDC_MB VALUE_BYTES
 *
 * COPY must be an external copy of a fixture; the helper rewrites it and never
 * knows the fixture path. Key and value generation, the key sequence and the
 * cache configuration come from map_lookup_profile.c by direct inclusion, so
 * they match the lookup runs. The timed region is exactly one loop of H5Mput
 * on a map reopened read/write, after one real cache statistics reset. Keys
 * (existing, random, duplicates allowed) and replacement values are computed
 * beforehand. A replacement is the stored value XOR 0xa5, a pure function of
 * the key, so duplicate keys get identical replacements and every replacement
 * differs from the stored bytes. Cache size is sampled before verification.
 * Flush and close are timed separately; neither is a durability measurement
 * (no fsync). The file is then reopened read-only and ALL entries are
 * verified: changed if and only if selected, and the count is unchanged.
 * Only "build" and "lookup" are forwarded to the included harness.
 */
#include <sys/stat.h>

#define main profile_main
#include "map_lookup_profile.c"
#undef main

static unsigned long long
file_bytes(const char *path)
{
    struct stat st;
    CHECK(stat(path, &st) == 0);
    return (unsigned long long)st.st_size;
}

static int
do_update(const char *path, size_t n, size_t nupd, int mdc_mb)
{
    unsigned char     *selected    = calloc(n, 1);
    unsigned char     *replacement = malloc(nupd * val_len);
    unsigned char     *original    = malloc(val_len);
    unsigned char     *got         = malloc(val_len);
    uint64_t          *keys        = malloc(nupd * sizeof *keys);
    hid_t              kt = H5T_STD_B64LE, vt = H5Tcopy(H5T_C_S1), fapl, f, m;
    size_t             distinct = 0, changed = 0, mx, minclean, cur;
    int                nent;
    double             t0, open_s, put_s, flush_s, close_s, hit;
    unsigned long long before, after;
    hsize_t            count = 0;

    CHECK(selected && replacement && original && got && keys);
    CHECK(vt >= 0 && H5Tset_size(vt, val_len) >= 0 && H5Tset_strpad(vt, H5T_STR_NULLPAD) >= 0);
    for (size_t i = 0; i < nupd; i++) {
        size_t idx = (size_t)(mix(i + 77) % n);
        keys[i]    = mix(idx);
        if (!selected[idx]) {
            selected[idx] = 1;
            distinct++;
        }
        make_val(keys[i], original);
        for (size_t b = 0; b < val_len; b++)
            replacement[i * val_len + b] = (unsigned char)(original[b] ^ 0xa5);
    }

    before = file_bytes(path);
    fapl   = make_fapl(mdc_mb);
    t0     = now();
    f      = H5Fopen(path, H5F_ACC_RDWR, fapl);
    m      = H5Mopen(f, "m", H5P_DEFAULT);
    CHECK(f >= 0 && m >= 0);
    open_s = now() - t0;
    CHECK(H5Freset_mdc_hit_rate_stats(f) >= 0);
    t0 = now();
    for (size_t i = 0; i < nupd; i++)
        CHECK(H5Mput(m, kt, &keys[i], vt, replacement + i * val_len, H5P_DEFAULT) >= 0);
    put_s = now() - t0;
    CHECK(H5Fget_mdc_hit_rate(f, &hit) >= 0);
    CHECK(H5Fget_mdc_size(f, &mx, &minclean, &cur, &nent) >= 0);
    t0 = now();
    CHECK(H5Fflush(f, H5F_SCOPE_LOCAL) >= 0);
    flush_s = now() - t0;
    t0      = now();
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0);
    close_s = now() - t0;
    after   = file_bytes(path);
    CHECK(H5Pclose(fapl) >= 0);

    fapl = make_fapl(0);
    f    = H5Fopen(path, H5F_ACC_RDONLY, fapl);
    m    = H5Mopen(f, "m", H5P_DEFAULT);
    CHECK(f >= 0 && m >= 0);
    CHECK(H5Mget_count(m, &count, H5P_DEFAULT) >= 0 && count == n);
    for (size_t idx = 0; idx < n; idx++) {
        uint64_t key = mix(idx);
        int      differs;
        CHECK(H5Mget(m, kt, &key, vt, got, H5P_DEFAULT) >= 0);
        make_val(key, original);
        differs = memcmp(got, original, val_len) != 0;
        if (selected[idx])
            for (size_t b = 0; b < val_len; b++)
                original[b] ^= 0xa5;
        CHECK(memcmp(got, original, val_len) == 0);
        CHECK(differs == (selected[idx] != 0));
        changed += (size_t)differs;
    }
    CHECK(changed == distinct);
    {
        uint64_t absent = mix(n + 123456789ULL);
        hbool_t  ex     = 1;
        CHECK(H5Mexists(m, kt, &absent, &ex, H5P_DEFAULT) >= 0 && !ex);
    }
    CHECK(H5Mget_count(m, &count, H5P_DEFAULT) >= 0 && count == n);
    CHECK(H5Mclose(m) >= 0 && H5Fclose(f) >= 0);
    CHECK(H5Pclose(fapl) >= 0 && H5Tclose(vt) >= 0);

    printf("op=update pattern=random updates=%zu entries=%zu distinct=%zu total=%.4f s per_op=%.3f us "
           "mdc_hit_rate=%.4f mdc_max=%zu mdc_cur=%zu mdc_entries=%d real_resets=1 open_s=%.6f "
           "flush_s=%.6f close_s=%.6f bytes_before=%llu bytes_after=%llu keys_verified=%zu changed=%zu "
           "verified=yes\n",
           nupd, n, distinct, put_s, put_s * 1e6 / (double)nupd, hit, mx, cur, nent, open_s, flush_s, close_s,
           before, after, n, changed);
    free(selected);
    free(replacement);
    free(original);
    free(got);
    free(keys);
    return 0;
}

int
main(int argc, char **argv)
{
    if (argc == 7 && strcmp(argv[1], "update") == 0) {
        size_t n = strtoul(argv[3], NULL, 10), nupd = strtoul(argv[4], NULL, 10);
        int    mdc = atoi(argv[5]);
        val_len    = strtoul(argv[6], NULL, 10);
        if (n == 0 || n > 1000000 || nupd == 0 || nupd > 1000000 || mdc < 0 || mdc > 64 || val_len == 0 ||
            val_len > 4096) {
            fprintf(stderr, "bounds\n");
            return 1;
        }
        return do_update(argv[2], n, nupd, mdc);
    }
    if (argc >= 2 && (strcmp(argv[1], "build") == 0 || strcmp(argv[1], "lookup") == 0))
        return profile_main(argc, argv);
    fprintf(stderr, "usage: %s update COPY ENTRIES UPDATES MDC_MB VALUE_BYTES\n", argv[0]);
    return 1;
}
