#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hdf5.h"
#include "H5FDdevelop.h"

#define CHECK(expr)                                                                                          \
    do {                                                                                                     \
        if (!(expr)) {                                                                                       \
            fprintf(stderr, "line %d: %s failed\n", __LINE__, #expr);                                        \
            return EXIT_FAILURE;                                                                             \
        }                                                                                                    \
    } while (0)

static const char dataset_name[] = "/value";
static const int  expected[]     = {17, 42};

static int
make_fixture(const char *path, int value)
{
    hid_t file, space, dataset;

    CHECK((file = H5Fcreate(path, H5F_ACC_EXCL, H5P_DEFAULT, H5P_DEFAULT)) >= 0);
    CHECK((space = H5Screate(H5S_SCALAR)) >= 0);
    CHECK((dataset = H5Dcreate2(file, dataset_name, H5T_STD_I32LE, space, H5P_DEFAULT, H5P_DEFAULT,
                                H5P_DEFAULT)) >= 0);
    CHECK(H5Dwrite(dataset, H5T_NATIVE_INT, H5S_ALL, H5S_ALL, H5P_DEFAULT, &value) >= 0);
    CHECK(H5Dclose(dataset) >= 0);
    CHECK(H5Sclose(space) >= 0);
    CHECK(H5Fclose(file) >= 0);
    return EXIT_SUCCESS;
}

int
main(int argc, char **argv)
{
    hid_t original, copy, second, files[2], space;
    char  config[80];

    if (argc == 4 && (strcmp(argv[1], "--near") == 0 || strcmp(argv[1], "--far") == 0)) {
        const haddr_t boundary = 8388608;
        const int     far      = strcmp(argv[1], "--far") == 0;
        unsigned char data     = 0xff;
        H5FD_t       *file;

        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, boundary + 1) >= 0);
        if (far) {
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, boundary, 1, &data) >= 0);
            CHECK(data == 0xca);
        }
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 1048576, 1, &data) >= 0);
        CHECK(data == 0);
        CHECK(H5FDget_eoa(file, H5FD_MEM_DRAW) == boundary + 1);
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--hot") == 0) {
        /* A sparse jump, a nearby miss followed by demand for the speculative page,
         * and a scan that would normally evict the reused prefix from four slots. */
        const unsigned pages[] = {1, 1, 2, 3, 60, 80, 100, 120, 1, 126, 127, 128};
        H5FD_t        *file;
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, 130 * 65536) >= 0);
        for (size_t i = 0; i < sizeof(pages) / sizeof(pages[0]); ++i) {
            unsigned char data = 0xff;
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, pages[i] * 65536, 1, &data) >= 0);
            CHECK(data == (pages[i] == 127 ? 0x35 : pages[i] == 128 ? 0xca : 0));
        }
        CHECK(H5FDget_eoa(file, H5FD_MEM_DRAW) == 130 * 65536);
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--scan") == 0) {
        /* One page per demand, in order, over pages 1..100 of one pack. */
        H5FD_t *file;
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, 130 * 65536) >= 0);
        for (unsigned page = 1; page <= 100; ++page) {
            unsigned char data = 0xff;
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, page * 65536, 1, &data) >= 0);
            CHECK(data == 0);
        }
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--wide") == 0) {
        /* One 20 page demand, longer than the 16 page ordinary run cap. */
        static unsigned char data[20 * 65536];
        H5FD_t              *file;
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, 130 * 65536) >= 0);
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 65536, sizeof(data), data) >= 0);
        for (size_t i = 0; i < sizeof(data); i++)
            CHECK(data[i] == 0);
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--read-boundary") == 0) {
        /* H5Fopen would warm the first pack by reading the superblock. */
        const haddr_t boundary = 8388608;
        unsigned char data[2 * 65536];
        H5FD_t       *file;

        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, boundary + 131072) >= 0);
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, boundary - 65536, sizeof(data), data) >= 0);
        for (size_t i = 0; i < sizeof(data); i++)
            CHECK(data[i] == (i < 65536 ? 0x35 : 0xca));
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 6 && strcmp(argv[1], "--tuner-wave") == 0) {
        /* Pack A is pages 0..127, pack B pages 128..129. Scan A page by page to grow the window, make one
         * demand read that spans A to B (a parallel batch), then return to the old frontier of A. */
        const unsigned scan_end = (unsigned)strtoul(argv[4], NULL, 10),
                       front    = (unsigned)strtoul(argv[5], NULL, 10);
        static unsigned char data[2 * 65536];
        H5FD_t              *file;

        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, 130 * 65536) >= 0);
        for (unsigned page = 1; page <= scan_end; ++page) {
            unsigned char one = 0xff;
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, page * 65536, 1, &one) >= 0);
            CHECK(one == 0);
        }
        /* Phase markers let the test server split its trace; the driver answers on stdin. */
        printf("PHASE grown\n");
        fflush(stdout);
        CHECK(getchar() == '\n');
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 127 * 65536, sizeof(data), data) >= 0);
        for (size_t i = 0; i < sizeof(data); i++)
            CHECK(data[i] == (i < 65536 ? 0x35 : 0xca));
        printf("PHASE batch\n");
        fflush(stdout);
        CHECK(getchar() == '\n');
        /* Return to the old frontier: three single page demands, in order. */
        for (unsigned page = front; page < front + 3; ++page) {
            unsigned char one = 0xff;
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, (haddr_t)page * 65536, 1, &one) >= 0);
            CHECK(one == 0);
        }
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--endpoint") == 0) {
        /* One open, two demands. A stock tool can issue more opens after an error. */
        H5FD_t       *file;
        unsigned char signature[8];
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, sizeof(signature)) >= 0);
        for (int i = 0; i < 2; ++i) {
            memset(signature, 0, sizeof(signature));
            CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 0, sizeof(signature), signature) >= 0);
            CHECK(memcmp(signature, "\211HDF\r\n\032\n", sizeof(signature)) == 0);
        }
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--lazy") == 0) {
        /* Open and close without a read: the deferred warm-up must cost no pack request. */
        H5FD_t *file;
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 4 && strcmp(argv[1], "--lazy-retry") == 0) {
        /* The first read fails inside the deferred warm-up; EOA is restored and the retry must warm again. */
        unsigned char data = 0xff;
        H5FD_t       *file;
        CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(original, "objstore", argv[3]) >= 0);
        CHECK((file = H5FDopen(argv[2], H5F_ACC_RDONLY, original, HADDR_MAX)) != NULL);
        CHECK(H5FDset_eoa(file, H5FD_MEM_DRAW, 130 * 65536) >= 0);
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 65536, 1, &data) < 0);
        CHECK(H5FDget_eoa(file, H5FD_MEM_DRAW) == 130 * 65536);
        CHECK(H5FDread(file, H5FD_MEM_DRAW, H5P_DEFAULT, 65536, 1, &data) >= 0);
        CHECK(data == 0);
        CHECK(H5FDclose(file) >= 0);
        CHECK(H5Pclose(original) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    if (argc == 5 && strcmp(argv[1], "--policies") == 0) {
        /* argv[2] is the store; argv[3] and argv[4] name the same commit, that differ in one policy field
         * (validation, locality, cache_bytes, prefetch_bytes or concurrency). Equal policies may share, but
         * different policies must not collapse. */
        hid_t              fapl[2], same, file[3];
        unsigned long long number[3];

        CHECK((fapl[0] = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(fapl[0], "objstore", argv[3]) >= 0);
        CHECK((fapl[1] = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(fapl[1], "objstore", argv[4]) >= 0);
        CHECK((same = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
        CHECK(H5Pset_driver_by_name(same, "objstore", argv[3]) >= 0);
        CHECK((file[0] = H5Fopen(argv[2], H5F_ACC_RDONLY, fapl[0])) >= 0);
        CHECK((file[1] = H5Fopen(argv[2], H5F_ACC_RDONLY, fapl[1])) >= 0);
        CHECK((file[2] = H5Fopen(argv[2], H5F_ACC_RDONLY, same)) >= 0);
        for (int i = 0; i < 3; i++) {
            unsigned long n = 0;
            CHECK(H5Fget_fileno(file[i], &n) >= 0);
            number[i] = n;
        }
        CHECK(number[0] == number[2]);
        CHECK(number[0] != number[1]);
        for (int i = 2; i >= 0; i--)
            CHECK(H5Fclose(file[i]) >= 0);
        CHECK(H5Pclose(same) >= 0);
        CHECK(H5Pclose(fapl[1]) >= 0);
        CHECK(H5Pclose(fapl[0]) >= 0);
        CHECK(H5close() >= 0);
        return EXIT_SUCCESS;
    }

    CHECK(argc == 4);
    if (strcmp(argv[1], "--make-fixtures") == 0) {
        CHECK(make_fixture(argv[2], expected[0]) == EXIT_SUCCESS);
        CHECK(make_fixture(argv[3], expected[1]) == EXIT_SUCCESS);
        return EXIT_SUCCESS;
    }

    CHECK((original = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    CHECK(H5Pset_driver_by_name(original, "objstore", argv[2]) >= 0);
    CHECK((copy = H5Pcopy(original)) >= 0);
    CHECK(H5Pclose(original) >= 0);
    CHECK(H5Pget_driver_config_str(copy, config, sizeof(config)) == (ssize_t)strlen(argv[2]));
    CHECK(strcmp(config, argv[2]) == 0);
    CHECK((second = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    CHECK(H5Pset_driver_by_name(second, "objstore", argv[3]) >= 0);
    CHECK((files[0] = H5Fopen(argv[1], H5F_ACC_RDONLY, copy)) >= 0);
    CHECK((files[1] = H5Fopen(argv[1], H5F_ACC_RDONLY, second)) >= 0);

    /* Read both commits with both file handles live, so aliasing cannot pass. */
    CHECK((space = H5Screate(H5S_SCALAR)) >= 0);
    for (int i = 0; i < 2; i++) {
        hid_t dataset;
        int   value = 0;

        CHECK((dataset = H5Dopen2(files[i], dataset_name, H5P_DEFAULT)) >= 0);
        CHECK(H5Dread(dataset, H5T_NATIVE_INT, space, H5S_ALL, H5P_DEFAULT, &value) >= 0);
        if (value != expected[i]) {
            fprintf(stderr, "%s: expected %d, got %d\n", argv[2 + i], expected[i], value);
            return EXIT_FAILURE;
        }
        CHECK(H5Dclose(dataset) >= 0);
    }
    CHECK(H5Sclose(space) >= 0);
    CHECK(H5Fclose(files[1]) >= 0);
    CHECK(H5Fclose(files[0]) >= 0);
    CHECK(H5Pclose(second) >= 0);

    CHECK(H5Eset_auto2(H5E_DEFAULT, NULL, NULL) >= 0);
    CHECK(H5Fopen(argv[1], H5F_ACC_RDWR, copy) < 0);
    CHECK(H5Eprint2(H5E_DEFAULT, stderr) >= 0);
    CHECK(H5Pclose(copy) >= 0);
    CHECK(H5close() >= 0);
    return EXIT_SUCCESS;
}
