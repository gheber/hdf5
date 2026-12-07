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

/*-------------------------------------------------------------------------
 *
 * Created:     H5Pmcpl.c
 *
 * Purpose:     Map creation property list class routines
 *
 *-------------------------------------------------------------------------
 */

/****************/
/* Module Setup */
/****************/

#include "H5Pmodule.h" /* This source code file is part of the H5P module */

/***********/
/* Headers */
/***********/
#include "H5private.h"  /* Generic Functions                        */
#include "H5Mprivate.h" /* Maps                                     */
#include "H5Eprivate.h" /* Error handling                           */
#include "H5Ppkg.h"     /* Property lists                           */

/****************/
/* Local Macros */
/****************/

/******************/
/* Local Typedefs */
/******************/

/********************/
/* Package Typedefs */
/********************/

/********************/
/* Local Prototypes */
/********************/

/* Property class callbacks */
static herr_t H5P__mcrt_reg_prop(H5P_genclass_t *pclass);

/*********************/
/* Package Variables */
/*********************/

/* Map create property list class library initialization object */
const H5P_libclass_t H5P_CLS_MCRT[1] = {{
    "map create",        /* Class name for debugging     */
    H5P_TYPE_MAP_CREATE, /* Class type                   */

    &H5P_CLS_OBJECT_CREATE_g, /* Parent class                 */
    &H5P_CLS_MAP_CREATE_g,    /* Pointer to class             */
    &H5P_CLS_MAP_CREATE_ID_g, /* Pointer to class ID          */
    &H5P_LST_MAP_CREATE_ID_g, /* Pointer to default property list ID */
    H5P__mcrt_reg_prop,       /* Default property registration routine */

    NULL, /* Class creation callback      */
    NULL, /* Class creation callback info */
    NULL, /* Class copy callback          */
    NULL, /* Class copy callback info     */
    NULL, /* Class close callback         */
    NULL  /* Class close callback info    */
}};

/*****************************/
/* Library Private Variables */
/*****************************/

/***************************/
/* Local Private Variables */
/***************************/

/* Do not let generic H5Pset, H5Premove, or H5Pcopy_prop change the cap used by
 * H5P_DEFAULT. A copy of the built-in list has its own ID and remains writable. */
static herr_t
H5P__mcrt_cap_writable(hid_t plist_id, const char H5_ATTR_UNUSED *name, size_t H5_ATTR_UNUSED size,
                       void H5_ATTR_UNUSED *value)
{
    FUNC_ENTER_PACKAGE_NOERR
    FUNC_LEAVE_NOAPI(plist_id == H5P_MAP_CREATE_DEFAULT ? FAIL : SUCCEED)
}

/*-------------------------------------------------------------------------
 * Function:    H5P__mcrt_reg_prop
 *
 * Purpose:     Register the map creation property list class's properties
 *
 * Return:      Non-negative on success/Negative on failure
 *-------------------------------------------------------------------------
 */
static herr_t
H5P__mcrt_reg_prop(H5P_genclass_t *pclass)
{
    const size_t max_block_size = H5M_CRT_HEAP_MAX_DIRECT_SIZE_DEF;
    herr_t       ret_value      = SUCCEED;

    FUNC_ENTER_PACKAGE

    /* Keep encoded MCPLs readable even in a library without map operations. */
    if (H5P__register_real(pclass, H5M_CRT_HEAP_MAX_DIRECT_SIZE_NAME, sizeof(max_block_size), &max_block_size,
                           NULL, H5P__mcrt_cap_writable, NULL, H5P__encode_size_t, H5P__decode_size_t,
                           H5P__mcrt_cap_writable, NULL, NULL, NULL) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTINSERT, FAIL, "can't register map heap block size");

done:
    FUNC_LEAVE_NOAPI(ret_value)
} /* end H5P__mcrt_reg_prop() */

/* Generic property operations can remove or replace a named property on a
 * private list. Never copy a replacement of a different size into a size_t. */
static bool
H5P__mcrt_has_heap_cap(const H5P_genplist_t *plist)
{
    H5P_genprop_t *prop = NULL;

    FUNC_ENTER_PACKAGE_NOERR
    prop = H5P__find_prop_plist(plist, H5M_CRT_HEAP_MAX_DIRECT_SIZE_NAME);
    FUNC_LEAVE_NOAPI(prop && prop->size == sizeof(size_t) && prop->set == H5P__mcrt_cap_writable)
}

/* Also used at creation: generic writes and decoded lists need not have gone
 * through the typed setter. Validate before publishing or using the value. */
herr_t
H5P_get_map_heap_block_size(H5P_genplist_t *plist, size_t *max_block_size)
{
    size_t size;
    herr_t ret_value = SUCCEED;

    FUNC_ENTER_NOAPI(FAIL)

    if (!H5P__mcrt_has_heap_cap(plist) || H5P_get(plist, H5M_CRT_HEAP_MAX_DIRECT_SIZE_NAME, &size) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTGET, FAIL, "can't get map heap block size");
    if (!H5M_valid_heap_block_size(size))
        HGOTO_ERROR(H5E_PLIST, H5E_BADVALUE, FAIL, "invalid map heap block size");
    *max_block_size = size;

done:
    FUNC_LEAVE_NOAPI(ret_value)
} /* end H5P_get_map_heap_block_size() */

#ifdef H5_HAVE_MAP_API
herr_t
H5Pset_map_heap_block_size(hid_t mcpl_id, size_t max_block_size)
{
    H5P_genplist_t *plist;
    herr_t          ret_value = SUCCEED;

    FUNC_ENTER_API(FAIL)

    if (!H5M_valid_heap_block_size(max_block_size))
        HGOTO_ERROR(H5E_ARGS, H5E_BADVALUE, FAIL, "map heap block size must be 8, 16, 32 or 64 KiB");
    if (NULL == (plist = H5P_object_verify(mcpl_id, H5P_MAP_CREATE, false)))
        HGOTO_ERROR(H5E_PLIST, H5E_BADTYPE, FAIL, "not a writable map creation property list");
    if (!H5P__mcrt_has_heap_cap(plist) ||
        H5P_set(plist, H5M_CRT_HEAP_MAX_DIRECT_SIZE_NAME, &max_block_size) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTSET, FAIL, "can't set map heap block size");

done:
    FUNC_LEAVE_API(ret_value)
} /* end H5Pset_map_heap_block_size() */

herr_t
H5Pget_map_heap_block_size(hid_t mcpl_id, size_t *max_block_size)
{
    H5P_genplist_t *plist;
    herr_t          ret_value = SUCCEED;

    FUNC_ENTER_API(FAIL)

    if (!max_block_size)
        HGOTO_ERROR(H5E_ARGS, H5E_BADVALUE, FAIL, "null map heap block size output");
    if (NULL == (plist = H5P_object_verify(mcpl_id, H5P_MAP_CREATE, true)))
        HGOTO_ERROR(H5E_PLIST, H5E_BADTYPE, FAIL, "not a map creation property list");
    if (H5P_get_map_heap_block_size(plist, max_block_size) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTGET, FAIL, "can't get map heap block size");

done:
    FUNC_LEAVE_API(ret_value)
} /* end H5Pget_map_heap_block_size() */
#endif /* H5_HAVE_MAP_API */
