/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 * Copyright by The HDF Group.                                               *
 * All rights reserved.                                                      *
 *                                                                           *
 * This file is part of HDF5.  The full HDF5 copyright notice, including     *
 * terms governing use, modification, and redistribution, is contained in    *
 * the LICENSE file, which can be found at the root of the source code       *
 * distribution tree, or in https://www.hdfgroup.org/licenses.               *
 * If you do not have access to either file, you may request a copy from     *
 * help@hdfgroup.org.                                                        *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

/*
 * DDL dump of a map object.  Provisional output:
 *
 *   MAP "name" {
 *      KEY_DATATYPE <datatype>;
 *      VALUE_DATATYPE <datatype>;
 *      COUNT <n>;
 *      <attributes>
 *      DATA {
 *         KEY <key> VALUE <value>;
 *      }
 *   }
 *
 * Only fixed-size atomic key and value types are supported (what the native
 * connector can store).  Entries are streamed through one reusable key buffer
 * and one reusable value buffer; the map is never read into memory as a whole.
 */
#include "H5private.h"
#include "h5tools.h"
#include "h5tools_dump.h"
#include "h5tools_str.h"
#include "h5tools_utils.h"
#include "h5trav.h"
#include "h5dump_extern.h"
#include "h5dump_ddl.h"

void
handle_maps(hid_t fid, const char *name, void H5_ATTR_UNUSED *data, int H5_ATTR_UNUSED pe,
            const char *display_name)
{
    hid_t map;

    if ((map = H5Oopen(fid, name, H5P_DEFAULT)) < 0) {
        error_msg("unable to open map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        return;
    }
    dump_function_table->dump_map_function(map, display_name ? display_name : name);
    if (H5Oclose(map) < 0)
        h5tools_setstatus(EXIT_FAILURE);
}

#ifndef H5_HAVE_MAP_API

void
dump_map(hid_t H5_ATTR_UNUSED map, const char H5_ATTR_UNUSED *name)
{
    error_msg("map objects are not supported: this HDF5 library was built without the map API\n");
    h5tools_setstatus(EXIT_FAILURE);
}

#else /* H5_HAVE_MAP_API */

/* Upper bound for the size of one key or value element */
#define MAP_ELEM_MAX ((size_t)1024 * 1024)

/* State shared with the H5Miterate callback */
typedef struct map_iter_t {
    const h5tool_format_t *fmt;
    h5tools_context_t     *ctx;
    hsize_t               *curr_pos;
    hid_t                  ktype;   /* stored key type (owned by the caller) */
    hid_t                  knative; /* key type used for display */
    hid_t                  vnative; /* value type requested from H5Mget */
    bool                   kconvert;
    size_t                 ksize; /* size of the stored key */
    void                  *kbuf;  /* max(stored, display) bytes */
    void                  *vbuf;  /* size of vnative */
    h5tools_str_t          kstr;
    h5tools_str_t          vstr;
    h5tools_str_t          line;
} map_iter_t;

static bool
map_render(const h5tool_format_t *fmt, h5tools_context_t *ctx, h5tools_str_t *buf, hsize_t *curr_pos)
{
    ctx->need_prefix = true;
    h5tools_render_element(rawoutstream, fmt, ctx, buf, curr_pos, (size_t)fmt->line_ncols, (hsize_t)0,
                           (hsize_t)0);
    if (rawoutstream && ferror(rawoutstream)) {
        error_msg("error writing map output\n");
        h5tools_setstatus(EXIT_FAILURE);
        return false;
    }
    return true;
}

/* Fixed-size atomic types only; variable-length strings and every other
 * class are refused, as is any size outside (0, MAP_ELEM_MAX]. */
static bool
map_check_type(hid_t tid, const char *what)
{
    size_t size = H5Tget_size(tid);

    switch (H5Tget_class(tid)) {
        case H5T_INTEGER:
        case H5T_FLOAT:
        case H5T_BITFIELD:
            break;
        case H5T_STRING:
            if (H5Tis_variable_str(tid) != 0) {
                error_msg("map %s datatype: variable-length strings are not supported\n", what);
                return false;
            }
            break;
        default:
            error_msg("map %s datatype: only fixed-size atomic types are supported\n", what);
            return false;
    }
    if (size == 0 || size > MAP_ELEM_MAX) {
        error_msg("map %s datatype: element size %zu is outside the supported range\n", what, size);
        return false;
    }
    return true;
}

/* Numeric types are shown in the native layout; strings keep their layout. */
static hid_t
map_display_type(hid_t tid)
{
    if (H5Tget_class(tid) == H5T_STRING)
        return H5Tcopy(tid);
    return H5Tget_native_type(tid, H5T_DIR_ASCEND);
}

static const char *
map_cstr(const h5tools_str_t *s)
{
    return s->s ? s->s : "";
}

static herr_t
map_iter_cb(hid_t map, const void *key, void *op_data)
{
    map_iter_t *it = (map_iter_t *)op_data;

    /* Look up with the stored key bytes exactly as the library handed them
     * over; the display copy below may be converted and lose that identity
     * (signed zero, NaN payloads). */
    if (H5Mget(map, it->ktype, key, it->vnative, it->vbuf, H5P_DEFAULT) < 0) {
        error_msg("unable to read the value of a map entry\n");
        return -1;
    }

    memcpy(it->kbuf, key, it->ksize);
    if (it->kconvert && H5Tconvert(it->ktype, it->knative, 1, it->kbuf, NULL, H5P_DEFAULT) < 0) {
        error_msg("unable to convert a map key for display\n");
        return -1;
    }

    h5tools_str_reset(&it->kstr);
    h5tools_str_reset(&it->vstr);
    h5tools_str_sprint(&it->kstr, it->fmt, map, it->knative, it->kbuf, it->ctx);
    h5tools_str_sprint(&it->vstr, it->fmt, map, it->vnative, it->vbuf, it->ctx);

    h5tools_str_reset(&it->line);
    h5tools_str_append(&it->line, "KEY %s VALUE %s;", map_cstr(&it->kstr), map_cstr(&it->vstr));
    if (!map_render(it->fmt, it->ctx, &it->line, it->curr_pos))
        return -1;
    return 0;
}

/* Iterate the entries.  Returns false on any failure (already reported). */
static bool
map_dump_entries(hid_t map, hid_t ktype, hid_t vtype, const h5tool_format_t *fmt, h5tools_context_t *ctx,
                 hsize_t *curr_pos)
{
    map_iter_t it;
    size_t     kn_size, vn_size;
    hsize_t    idx = 0;
    bool       ok  = false;

    memset(&it, 0, sizeof(it));
    it.fmt      = fmt;
    it.ctx      = ctx;
    it.curr_pos = curr_pos;
    it.ktype    = ktype;
    it.knative  = H5I_INVALID_HID;
    it.vnative  = H5I_INVALID_HID;

    if (!map_check_type(ktype, "key") || !map_check_type(vtype, "value"))
        goto done;

    if ((it.knative = map_display_type(ktype)) < 0 || (it.vnative = map_display_type(vtype)) < 0) {
        error_msg("unable to determine the native datatype of the map\n");
        goto done;
    }
    if (!map_check_type(it.knative, "key") || !map_check_type(it.vnative, "value"))
        goto done;

    it.ksize = H5Tget_size(ktype);
    kn_size  = H5Tget_size(it.knative);
    vn_size  = H5Tget_size(it.vnative);

    if ((it.kbuf = malloc(it.ksize > kn_size ? it.ksize : kn_size)) == NULL ||
        (it.vbuf = malloc(vn_size)) == NULL) {
        error_msg("unable to allocate map entry buffers\n");
        goto done;
    }

    {
        htri_t eq = H5Tequal(ktype, it.knative);
        if (eq < 0) {
            error_msg("unable to compare map key datatypes\n");
            goto done;
        }
        it.kconvert = (eq == 0);
    }

    if (H5Miterate(map, &idx, ktype, map_iter_cb, &it, H5P_DEFAULT) < 0) {
        error_msg("error iterating over the map entries\n");
        goto done;
    }
    ok = true;

done:
    free(it.kbuf);
    free(it.vbuf);
    h5tools_str_close(&it.kstr);
    h5tools_str_close(&it.vstr);
    h5tools_str_close(&it.line);
    if (it.knative >= 0)
        H5Tclose(it.knative);
    if (it.vnative >= 0)
        H5Tclose(it.vnative);
    return ok;
}

/* Name of the map as reached from the root: absolute names are used as is,
 * relative ones are appended to the group prefix. */
static char *
map_full_name(const char *name)
{
    const char *pfx = (prefix && name[0] != '/') ? prefix : "";
    size_t      len = strlen(pfx) + strlen(name) + 2;
    char       *out = (char *)malloc(len);

    if (out == NULL)
        return NULL;
    if (name[0] == '/')
        snprintf(out, len, "%s", name);
    else
        snprintf(out, len, "%s/%s", pfx, name);
    return out;
}

void
dump_map(hid_t map, const char *name)
{
    h5tools_context_t ctx;
    h5tools_str_t     buffer;
    h5tool_format_t   fmt      = h5tools_dataformat;
    hsize_t           curr_pos = 0;
    hid_t             ktype = H5I_INVALID_HID, vtype = H5I_INVALID_HID, mcpl = H5I_INVALID_HID;
    unsigned          attr_crt_order_flags = 0;
    H5O_info2_t       oinfo;
    hsize_t           count  = 0;
    bool              opened = false; /* block header written, so the trailer must be too */

    if (!h5tools_dump_header_format || bin_output || dump_opts.usingdasho || dump_opts.display_packed_bits) {
        error_msg("map objects are not supported with binary output (-b), -o or packed bits (-M)\n");
        h5tools_setstatus(EXIT_FAILURE);
        return;
    }

    memset(&buffer, 0, sizeof(buffer));
    memset(&ctx, 0, sizeof(ctx));
    ctx.indent_level = dump_indent / COL;
    ctx.cur_column   = dump_indent;

    if (fp_format) {
        fmt.fmt_double = fp_format;
        fmt.fmt_float  = fp_format;
    }
    if (fp_lformat)
        fmt.fmt_ldouble = fp_lformat;
    if (complex_format) {
        fmt.fmt_double_complex = complex_format;
        fmt.fmt_float_complex  = complex_format;
    }
    if (h5tools_nCols == 0) {
        fmt.line_ncols    = 65535;
        fmt.line_per_line = 1;
    }
    else
        fmt.line_ncols = h5tools_nCols;
    fmt.do_escape = dump_opts.display_escape;

    /* Header */
    h5tools_str_reset(&buffer);
    h5tools_str_append(&buffer, "MAP \"%s\" %s", name, h5tools_dump_header_format->datasetblockbegin);
    if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
        goto done;
    opened = true;

    ctx.indent_level++;
    dump_indent += COL;

    /* Alias detection, same rule as datasets and datatypes */
    if (H5Oget_info3(map, &oinfo, H5O_INFO_BASIC) < 0) {
        error_msg("unable to get object information for map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }
    if (oinfo.rc > 1 || hit_elink) {
        obj_t *found_obj = map_table ? search_obj(map_table, &oinfo.token) : NULL;

        if (found_obj == NULL) {
            error_msg("internal error (file %s:line %d)\n", __FILE__, __LINE__);
            h5tools_setstatus(EXIT_FAILURE);
            goto closeblock;
        }
        if (found_obj->displayed) {
            h5tools_str_reset(&buffer);
            h5tools_str_append(&buffer, "%s \"%s\"", HARDLINK, found_obj->objname);
            if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
                goto closeblock;
            goto closeblock;
        }

        found_obj->displayed = true;
        {
            char *full = map_full_name(name);

            if (full) {
                free(found_obj->objname);
                found_obj->objname = full;
            }
            /* on allocation failure the table name stays; later links
             * then point at the traversal name, still a valid path */
        }
    }

    /* Datatypes */
    if ((ktype = H5Mget_key_type(map)) < 0 || (vtype = H5Mget_val_type(map)) < 0) {
        error_msg("unable to get the datatypes of map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }

    h5tools_str_reset(&buffer);
    h5tools_str_append(&buffer, "KEY_DATATYPE ");
    ctx.need_prefix = true;
    if (h5tools_print_datatype(rawoutstream, &buffer, &fmt, &ctx, ktype, false) < 0) {
        error_msg("unable to print the key datatype of map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }
    h5tools_str_append(&buffer, ";");
    if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
        goto closeblock;

    h5tools_str_reset(&buffer);
    h5tools_str_append(&buffer, "VALUE_DATATYPE ");
    ctx.need_prefix = true;
    if (h5tools_print_datatype(rawoutstream, &buffer, &fmt, &ctx, vtype, false) < 0) {
        error_msg("unable to print the value datatype of map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }
    h5tools_str_append(&buffer, ";");
    if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
        goto closeblock;

    if (H5Mget_count(map, &count, H5P_DEFAULT) < 0) {
        error_msg("unable to get the entry count of map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }
    h5tools_str_reset(&buffer);
    h5tools_str_append(&buffer, "COUNT %" PRIuHSIZE ";", count);
    if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
        goto closeblock;

    /* Attributes */
    if ((mcpl = H5Mget_create_plist(map)) < 0 ||
        H5Pget_attr_creation_order(mcpl, &attr_crt_order_flags) < 0) {
        error_msg("unable to get the creation properties of map \"%s\"\n", name);
        h5tools_setstatus(EXIT_FAILURE);
        goto closeblock;
    }
    attr_iteration(map, attr_crt_order_flags);

    /* Entries: only when data is requested (not with -H) */
    if (dump_opts.display_data) {
        h5tools_str_reset(&buffer);
        h5tools_str_append(&buffer, "DATA %s", h5tools_dump_header_format->datasetblockbegin);
        if (!map_render(&fmt, &ctx, &buffer, &curr_pos))
            goto closeblock;

        ctx.indent_level++;
        dump_indent += COL;
        if (!map_dump_entries(map, ktype, vtype, &fmt, &ctx, &curr_pos))
            h5tools_setstatus(EXIT_FAILURE);
        dump_indent -= COL;
        ctx.indent_level--;

        h5tools_str_reset(&buffer);
        h5tools_str_append(&buffer, "%s", h5tools_dump_header_format->datasetblockend);
        map_render(&fmt, &ctx, &buffer, &curr_pos);
    }

closeblock:
    dump_indent -= COL;
    ctx.indent_level--;

done:
    if (opened) {
        h5tools_str_reset(&buffer);
        h5tools_str_append(&buffer, "%s", h5tools_dump_header_format->datasetblockend);
        map_render(&fmt, &ctx, &buffer, &curr_pos);
    }
    h5tools_str_close(&buffer);
    if (mcpl >= 0)
        H5Pclose(mcpl);
    if (ktype >= 0)
        H5Tclose(ktype);
    if (vtype >= 0)
        H5Tclose(vtype);
    /* the map itself belongs to the caller */
}

#endif /* H5_HAVE_MAP_API */
