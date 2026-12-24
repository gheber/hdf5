#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "hdf5.h"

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

    if (argc == 5 && strcmp(argv[1], "--policies") == 0) {
        /* argv[2] is the store; argv[3] and argv[4] name the same commit, that differ in one policy field
         * (validation, locality or cache_bytes) in the second. Equal policies may share one open file, but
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
