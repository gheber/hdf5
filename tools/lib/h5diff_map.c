/*
 * Copyright by The HDF Group.
 * All rights reserved.
 * See LICENSE in the source root for licensing information.
 */

#include "H5private.h"
#include "h5diff.h"
#include "h5tools_utils.h"

#ifdef H5_HAVE_MAP_API

typedef struct diff_map_t {
    hid_t       maps[2];
    hid_t       key_type;
    size_t      key_size;
    void       *values[2];
    diff_opt_t  value_opts;
    const char *paths[2];
    hsize_t     nfound;
    bool        reverse;
} diff_map_t;

/* Keys must never pass through a display or native-type conversion. */
static void
print_map_key(const void *key, size_t size)
{
    const unsigned char *bytes = (const unsigned char *)key;

    parallel_print("key bytes 0x");
    for (size_t i = 0; i < size; i++)
        parallel_print("%02x", (unsigned)bytes[i]);
}

static bool
map_fixed_type(hid_t type)
{
    H5T_class_t cls = H5Tget_class(type);

    return cls == H5T_INTEGER || cls == H5T_FLOAT || cls == H5T_BITFIELD ||
           (cls == H5T_STRING && H5Tis_variable_str(type) == 0);
}

static bool
map_native_number(hid_t type, H5T_class_t cls)
{
    if (cls == H5T_FLOAT)
        return H5Tequal(type, H5T_NATIVE_FLOAT) > 0 || H5Tequal(type, H5T_NATIVE_DOUBLE) > 0 ||
               H5Tequal(type, H5T_NATIVE_LDOUBLE) > 0
#ifdef H5_HAVE__FLOAT16
               || H5Tequal(type, H5T_NATIVE_FLOAT16) > 0
#endif
            ;
    return H5Tequal(type, H5T_NATIVE_SCHAR) > 0 || H5Tequal(type, H5T_NATIVE_UCHAR) > 0 ||
           H5Tequal(type, H5T_NATIVE_SHORT) > 0 || H5Tequal(type, H5T_NATIVE_USHORT) > 0 ||
           H5Tequal(type, H5T_NATIVE_INT) > 0 || H5Tequal(type, H5T_NATIVE_UINT) > 0 ||
           H5Tequal(type, H5T_NATIVE_LONG) > 0 || H5Tequal(type, H5T_NATIVE_ULONG) > 0 ||
           H5Tequal(type, H5T_NATIVE_LLONG) > 0 || H5Tequal(type, H5T_NATIVE_ULLONG) > 0;
}

/* The reverse pass finds only keys absent from the first map. */
static herr_t
compare_map_entry(hid_t map_id, const void *key, void *op_data)
{
    diff_map_t *data  = (diff_map_t *)op_data;
    diff_opt_t  opts  = data->value_opts;
    unsigned    side  = data->reverse ? 1 : 0;
    bool        print = !opts.mode_quiet && (opts.mode_report || opts.mode_verbose);
    bool        exists;
    hsize_t     found;

    if (H5Mexists(data->maps[1 - side], data->key_type, key, &exists, H5P_DEFAULT) < 0)
        return FAIL;
    if (!exists) {
        if (print) {
            print_map_key(key, data->key_size);
            parallel_print(" only in %s map <%s>\n", side ? "second" : "first", data->paths[side]);
        }
        data->nfound++;
    }
    else if (!data->reverse) {
        if (H5Mget(map_id, data->key_type, key, opts.m_tid, data->values[0], H5P_DEFAULT) < 0 ||
            H5Mget(data->maps[1], data->key_type, key, opts.m_tid, data->values[1], H5P_DEFAULT) < 0)
            return FAIL;

        /* The shared string comparator reports the shorter string first, second on ties. */
        if (H5Tget_class(opts.m_tid) == H5T_STRING && (H5Tget_strpad(opts.m_tid) != H5T_STR_NULLTERM ||
                                                       strlen(data->values[0]) >= strlen(data->values[1]))) {
            char *name = opts.obj_name[0];

            opts.obj_name[0] = opts.obj_name[1];
            opts.obj_name[1] = name;
        }
        if (opts.count_bool)
            opts.count -= data->nfound;
        /* Count silently first, so the exact key precedes its value report. */
        opts.mode_quiet = 1;
        found           = diff_array(data->values[0], data->values[1], &opts, data->maps[0], data->maps[1]);
        if (opts.count_bool && found > opts.count)
            found = opts.count;
        if (found && print) {
            print_map_key(key, data->key_size);
            parallel_print(" different value\n");
            opts.mode_quiet = 0;
            diff_array(data->values[0], data->values[1], &opts, data->maps[0], data->maps[1]);
        }
        data->nfound += found;
        data->value_opts.err_stat = opts.err_stat;
        data->value_opts.not_cmp |= opts.not_cmp;
        if (opts.err_stat)
            return FAIL;
    }
    return data->value_opts.count_bool && data->nfound >= data->value_opts.count ? 1 : 0;
}

/* Compare fixed atomic values with h5diff semantics; memory is independent of entry count. */
hsize_t
diff_map(hid_t map1_id, hid_t map2_id, const char *path1, const char *path2, diff_opt_t *opts)
{
    diff_map_t  data      = {0};
    hid_t       keys[2]   = {H5I_INVALID_HID, H5I_INVALID_HID};
    hid_t       values[2] = {H5I_INVALID_HID, H5I_INVALID_HID};
    hid_t       native[2] = {H5I_INVALID_HID, H5I_INVALID_HID};
    size_t      sizes[2];
    H5T_class_t cls;
    hsize_t     idx;
    herr_t      status;
    htri_t      equal;
    const char *reason             = NULL;
    char        value_names[2][13] = {"first value", "second value"};

    data.maps[0]    = map1_id;
    data.maps[1]    = map2_id;
    data.paths[0]   = path1;
    data.paths[1]   = path2;
    data.value_opts = *opts;

    if (opts->sset[0] || opts->sset[1]) {
        reason = "map subsetting is not supported (maps have no dataspace)";
        goto unsupported;
    }
    for (unsigned i = 0; i < 2; i++) {
        if ((keys[i] = H5Mget_key_type(data.maps[i])) < 0 || (values[i] = H5Mget_val_type(data.maps[i])) < 0)
            goto error;
        if (!map_fixed_type(keys[i]) || !map_fixed_type(values[i])) {
            reason = "map comparison supports only fixed atomic datatypes";
            goto unsupported;
        }
    }
    if ((equal = H5Tequal(keys[0], keys[1])) < 0)
        goto error;
    if (!equal) {
        reason = "map key datatypes differ; exact key matching requires identical stored datatypes";
        goto unsupported;
    }
    data.key_type = keys[0];
    if (!(data.key_size = H5Tget_size(keys[0])))
        goto error;

    cls = H5Tget_class(values[0]);
    if (cls != H5Tget_class(values[1]) ||
        (cls == H5T_INTEGER && H5Tget_sign(values[0]) != H5Tget_sign(values[1]))) {
        reason = "map value datatypes have incompatible classes or integer signs";
        goto unsupported;
    }
    if ((equal = H5Tequal(values[0], values[1])) < 0)
        goto error;
    if (cls == H5T_STRING && !equal) {
        reason = "map string value datatypes must be identical";
        goto unsupported;
    }
    if (!equal && !opts->mode_quiet && opts->mode_verbose)
        parallel_print("Warning: map value datatypes differ for <%s> and <%s>; comparing converted values\n",
                       path1, path2);
    for (unsigned i = 0; i < 2; i++) {
        if ((native[i] = H5Tget_native_type(values[i], H5T_DIR_DEFAULT)) < 0 ||
            !(sizes[i] = H5Tget_size(native[i])))
            goto error;
    }
    if (match_up_memsize(values[0], values[1], &native[0], &native[1], &sizes[0], &sizes[1]) < 0)
        goto error;
    if (H5Tequal(native[0], native[1]) <= 0 ||
        ((cls == H5T_INTEGER || cls == H5T_FLOAT) && !map_native_number(native[0], cls))) {
        reason = "map value datatypes have no common supported native representation";
        goto unsupported;
    }

    /* The extra zero byte bounds strlen in the existing fixed-string comparator. */
    if (sizes[0] == SIZE_MAX || !(data.values[0] = calloc(sizes[0] + 1, 1)) ||
        !(data.values[1] = calloc(sizes[0] + 1, 1)))
        goto error;
    data.value_opts.m_tid      = native[0];
    data.value_opts.m_size     = sizes[0];
    data.value_opts.rank       = 0;
    data.value_opts.nelmts     = 1;
    data.value_opts.hs_nelmts  = 1;
    data.value_opts.print_dims = 0;
    /* These names are borrowed only by the local scalar comparator. */
    data.value_opts.obj_name[0] = value_names[0];
    data.value_opts.obj_name[1] = value_names[1];

    idx = 0;
    if ((status = H5Miterate(map1_id, &idx, keys[0], compare_map_entry, &data, H5P_DEFAULT)) < 0)
        goto error;
    if (!status) {
        data.reverse = true;
        idx          = 0;
        if (H5Miterate(map2_id, &idx, keys[0], compare_map_entry, &data, H5P_DEFAULT) < 0)
            goto error;
    }
    opts->not_cmp |= data.value_opts.not_cmp;
    goto done;

unsupported:
    opts->not_cmp = 1;
    if (!opts->mode_quiet)
        parallel_print("Not comparable: <%s> and <%s>: %s\n", path1, path2, reason);
error:
    opts->err_stat = H5DIFF_ERR;
    if (!reason && !opts->mode_quiet)
        error_msg("map comparison failed: <%s> and <%s>\n", path1, path2);
done:
    free(data.values[0]);
    free(data.values[1]);
    for (unsigned i = 0; i < 2; i++) {
        H5E_BEGIN_TRY
        {
            if (native[i] >= 0 && H5Tclose(native[i]) < 0)
                opts->err_stat = H5DIFF_ERR;
            if (values[i] >= 0 && H5Tclose(values[i]) < 0)
                opts->err_stat = H5DIFF_ERR;
            if (keys[i] >= 0 && H5Tclose(keys[i]) < 0)
                opts->err_stat = H5DIFF_ERR;
        }
        H5E_END_TRY
    }
    return data.nfound;
}
#endif
