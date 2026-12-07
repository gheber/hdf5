#!/usr/bin/env python3
"""Isolated opt-in map heap block test; no production source edits.

Run stages sequentially: baseline, prototype, tools, generate, check, timings,
creation, updates, parity, audit, cleanup-check (updates and parity are optional). Artifacts and fresh baseline source snapshots stay outside git.
The report documents the bounded experimental API and measured workload matrix.
"""
import argparse
import difflib
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import statistics
import struct
import subprocess
import tarfile
import time

CAPS = (64, 32, 16, 8)
PROP = "map_heap_max_direct_size"
# The original three-object experiment is also used by the historical parity and getter controls.
CHANGED = ("H5Mnative.c", "H5Pmcpl.c", "H5HF.c")

REGISTRATION = '''/* H5Pset bypasses the typed setter; H5Pcopy_prop replaces a property by deleting it first.
 * Protect this property on the built-in list, not the whole property class. */
static herr_t
H5P__mcrt_cap_writable(hid_t plist_id, const char H5_ATTR_UNUSED *name, size_t H5_ATTR_UNUSED size,
                       void H5_ATTR_UNUSED *value)
{
    FUNC_ENTER_PACKAGE_NOERR
    FUNC_LEAVE_NOAPI(plist_id == H5P_MAP_CREATE_DEFAULT ? FAIL : SUCCEED)
}

static herr_t
H5P__mcrt_reg_prop(H5P_genclass_t *pclass)
{
    const size_t bytes = MAP_HEAP_OPTION_DEFAULT;
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_PACKAGE
    if (H5P__register_real(pclass, MAP_HEAP_OPTION_NAME, sizeof(bytes), &bytes,
                           NULL, H5P__mcrt_cap_writable, NULL, H5P__encode_size_t, H5P__decode_size_t,
                           H5P__mcrt_cap_writable, NULL, NULL, NULL) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTINSERT, FAIL, "can't register map heap block size");
done:
    FUNC_LEAVE_NOAPI(ret_value)
} /* end H5P__mcrt_reg_prop() */

herr_t
H5Pset_map_heap_block_size(hid_t mcpl_id, size_t bytes)
{
    H5P_genplist_t *plist;
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_API(FAIL)
    if (bytes < 8192 || bytes > 65536 || (bytes & (bytes - 1)))
        HGOTO_ERROR(H5E_ARGS, H5E_BADVALUE, FAIL, "map block cap must be 8, 16, 32 or 64 KiB");
    if (NULL == (plist = H5P_object_verify(mcpl_id, H5P_MAP_CREATE, false)))
        HGOTO_ERROR(H5E_PLIST, H5E_BADTYPE, FAIL, "not a map creation property list");
    if (H5P_set(plist, MAP_HEAP_OPTION_NAME, &bytes) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTSET, FAIL, "can't set map heap block size");
done:
    FUNC_LEAVE_API(ret_value)
}

herr_t
H5Pget_map_heap_block_size(hid_t mcpl_id, size_t *bytes)
{
    H5P_genplist_t *plist;
    herr_t ret_value = SUCCEED;
    FUNC_ENTER_API(FAIL)
    if (!bytes)
        HGOTO_ERROR(H5E_ARGS, H5E_BADVALUE, FAIL, "null map heap block size output");
    if (NULL == (plist = H5P_object_verify(mcpl_id, H5P_MAP_CREATE, true)))
        HGOTO_ERROR(H5E_PLIST, H5E_BADTYPE, FAIL, "not a map creation property list");
    if (H5P_get(plist, MAP_HEAP_OPTION_NAME, bytes) < 0)
        HGOTO_ERROR(H5E_PLIST, H5E_CANTGET, FAIL, "can't get map heap block size");
done:
    FUNC_LEAVE_API(ret_value)
}
'''
ACCESSOR = '''
/* Isolated prototype accessor; it copies a scalar, not a borrowed header. */
hsize_t
H5HF_map_max_direct_size(const H5HF_t *heap)
{
    FUNC_ENTER_NOAPI_NOINIT_NOERR
    assert(heap);
    FUNC_LEAVE_NOAPI(heap->hdr->man_dtable.cparam.max_direct_size)
}
'''
INSPECTOR = r'''
#define H5HF_FRIEND
#include "hdf5.h"
#include "H5private.h"
#include "H5ACprivate.h"
#include "H5CXprivate.h"
#include "H5HFpkg.h"
#include "H5Mnativeprivate.h"
#include "H5Oprivate.h"
#include "H5VLprivate.h"
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr,"failed line %d: %s\n",__LINE__,#c); return 2; } } while(0)
int main(int argc, char **argv)
{
    H5CX_node_t ctx = {{0}, NULL};
    H5O_loc_t *loc; H5O_map_t *info; H5HF_t *heap;
    haddr_t previous_tag;
    hid_t p, f, m;
    REQUIRE((argc == 2 || argc == 3) && H5open() >= 0);
    REQUIRE((p = H5Pcreate(H5P_FILE_ACCESS)) >= 0);
    REQUIRE(H5Pset_libver_bounds(p,H5F_LIBVER_LATEST,H5F_LIBVER_LATEST) >= 0);
    REQUIRE((f=H5Fopen(argv[1],H5F_ACC_RDONLY,p)) >= 0);
    REQUIRE((m=H5Mopen(f,argc == 3 ? argv[2] : "m",H5P_DEFAULT)) >= 0);
    REQUIRE(H5CX_push(&ctx) >= 0 && (loc=H5M_native_oloc(H5VL_object(m))) != NULL);
    H5AC_tag(loc->addr,&previous_tag);
    REQUIRE((info=H5O_msg_read(loc,H5O_MAP_ID,NULL)) != NULL);
    REQUIRE((heap=H5HF_open(loc->file,info->heap_addr)) != NULL);
    printf("{\"heap_addr\":%llu,\"max_direct_size\":%llu,\"max_man_size\":%u,"
           "\"start_block_size\":%llu,\"width\":%u,\"max_index\":%u,\"id_len\":%u,"
           "\"checksums\":%u,\"direct_overhead\":%zu,\"managed_objects\":%llu,"
           "\"tiny_objects\":%llu,\"huge_objects\":%llu}\n",
           (unsigned long long)info->heap_addr,
           (unsigned long long)heap->hdr->man_dtable.cparam.max_direct_size,
           heap->hdr->max_man_size,
           (unsigned long long)heap->hdr->man_dtable.cparam.start_block_size,
           (unsigned)heap->hdr->man_dtable.cparam.width,
           (unsigned)heap->hdr->man_dtable.cparam.max_index,heap->hdr->id_len,
           (unsigned)heap->hdr->checksum_dblocks,(size_t)H5HF_MAN_ABS_DIRECT_OVERHEAD(heap->hdr),
           (unsigned long long)heap->hdr->man_nobjs,(unsigned long long)heap->hdr->tiny_nobjs,
           (unsigned long long)heap->hdr->huge_nobjs);
    REQUIRE(H5HF_close(heap) >= 0); H5O_msg_free(H5O_MAP_ID,info);
    H5AC_tag(previous_tag,NULL);
    REQUIRE(H5CX_pop(false) >= 0 && H5Mclose(m) >= 0 && H5Fclose(f) >= 0 && H5Pclose(p) >= 0);
    return 0;
}
'''


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n")


BOUND_ENV = ('LD_LIBRARY_PATH', 'MAP_HEAP_CAP_KIB', 'MAP_HEAP_RESET_EACH_PASS',
             'LOOKUP_CHECK_BAD_AT', 'HDF5_DRIVER', 'HDF5_VOL_CONNECTOR')


def binding(argv, cwd, env):
    """Identify the executable and HDF5 library actually selected for a run."""
    env = os.environ if env is None else env
    exe = argv[3] if argv[0] == 'taskset' and len(argv) > 3 else argv[0]
    path = Path(exe) if os.path.isabs(exe) else Path(cwd or '.')/exe
    exe_hash = sha(path) if path.is_file() else None
    lib = None
    if env.get('LD_LIBRARY_PATH'):
        found = Path(env['LD_LIBRARY_PATH'])/'libhdf5.so'
        lib = {'path': str(found.resolve()), 'sha256': sha(found)} if found.exists() else None
    return {'executable': exe, 'executable_sha256': exe_hash, 'library': lib,
            'env': {name: env.get(name) for name in BOUND_ENV}}


def run(argv, log, *, cwd=None, env=None, expected=0, resume=True):
    """A completed receipt is reusable; a log without one is indeterminate."""
    argv = [str(x) for x in argv]
    receipt = log.with_suffix(log.suffix + ".json")
    if receipt.exists() and resume:
        old = json.loads(receipt.read_text())
        assert old['argv'] == argv and old['exit_code'] == expected
        assert old['log_sha256'] == sha(log)
        if 'binding' in old:
            assert old['binding'] == binding(argv, cwd, env), f"binding changed: {log}"
        return log.read_text().split('\n', 1)[1]
    if log.exists():
        raise RuntimeError(f"inspect existing attempt before retry: {log}")
    log.parent.mkdir(parents=True, exist_ok=True)
    bound = binding(argv, cwd, env)
    start = time.monotonic()
    with log.open('w') as stream:
        stream.write('# ' + shlex.join(argv) + '\n'); stream.flush()
        result = subprocess.run(argv, cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT)
    save(receipt, {'argv': argv, 'cwd': str(cwd), 'exit_code': result.returncode,
                   'elapsed_s': time.monotonic()-start, 'log_sha256': sha(log),
                   'binding': bound})
    if result.returncode != expected:
        raise RuntimeError(f"exit {result.returncode}: {log}\n{log.read_text()[-3500:]}")
    return log.read_text().split('\n', 1)[1]


def env_for(out, variant='option', cap=0):
    env = os.environ.copy()
    for name in ('LOOKUP_CHECK_BAD_AT', 'MAP_HEAP_RESET_EACH_PASS', 'HDF5_DRIVER', 'HDF5_VOL_CONNECTOR'):
        env.pop(name, None)
    env['LD_LIBRARY_PATH'] = str(out/'option' if variant == 'option' else out/'base/bin')
    env['MAP_HEAP_CAP_KIB'] = str(cap)
    return env


def transform(src):
    result = {name: (src/'src'/name).read_text() for name in CHANGED}
    text = result['H5Pmcpl.c']
    start = text.index('static herr_t\nH5P__mcrt_reg_prop(')
    text = text[:start] + REGISTRATION
    text = text.replace('#include "H5Ppkg.h"', '#include "map_heap_option.h"\n#include "H5Ppkg.h"', 1)
    result['H5Pmcpl.c'] = text

    # Select the MCPL filter once per list. Both the size query and the write go through it,
    # before H5P__encode_cb counts or writes even the property name. All other classes keep
    # the original iterator. Do not change the size_t codec or the decoder.
    text = (src/'src/H5Pencdec.c').read_text()
    text = text.replace('#include "H5Ppkg.h"', '#include "map_heap_option.h"\n#include "H5Ppkg.h"', 1)
    anchor = '} /* end H5P__encode_cb() */'
    assert text.count(anchor) == 1
    text = text.replace(anchor, anchor + '''

static int
H5P__encode_mcpl_cb(H5P_genprop_t *prop, void *udata)
{
    if (prop->encode == H5P__encode_size_t && strcmp(prop->name, MAP_HEAP_OPTION_NAME) == 0 &&
        *(const size_t *)prop->value == MAP_HEAP_OPTION_DEFAULT)
        return H5_ITER_CONT;
    return H5P__encode_cb(prop, udata);
}
''')
    anchor = '    if (H5P__iterate_plist(plist, enc_all_prop, &idx, H5P__encode_cb, &udata) < 0)'
    assert text.count(anchor) == 1
    text = text.replace(anchor, '''    H5P_iterate_int_t encode_prop =
        plist->pclass->type == H5P_TYPE_MAP_CREATE ? H5P__encode_mcpl_cb : H5P__encode_cb;
    if (H5P__iterate_plist(plist, enc_all_prop, &idx, encode_prop, &udata) < 0)''')
    result['H5Pencdec.c'] = text

    text = result['H5Mnative.c']
    text = text.replace('#include "H5Pprivate.h"', '#include "H5Pprivate.h"\n#include "map_heap_option.h"\n#include "map_heap_option_internal.h"', 1)
    old = '    size_t          key_size, val_size;'
    assert text.count(old) == 1
    text = text.replace(old, '    size_t          key_size, val_size, block_size;')
    # One predicate for creation, the stored-cap getter and the storage copy.
    anchor = 'static H5M_native_t *\nH5M__native_create(H5F_t *f, const H5M_native_create_t *crt)\n{'
    assert text.count(anchor) == 1
    text = text.replace(anchor, '''/* Valid experimental caps: a power of two from 8 KiB through 64 KiB. */
static bool
H5M__valid_block_size(hsize_t size)
{
    return size >= 8192 && size <= 65536 && (size & (size - 1)) == 0;
}

''' + anchor)
    anchor = '    if (pline.nused)\n'
    assert text.count(anchor) == 1
    text = text.replace(anchor, '''    if (H5P_get(plist, MAP_HEAP_OPTION_NAME, &block_size) < 0 || !H5M__valid_block_size((hsize_t)block_size))
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, NULL, "invalid map heap block cap");
''' + anchor)
    anchor = 'hc.managed.max_direct_size  = H5O_FHEAP_MAN_MAX_DIRECT_SIZE;'
    assert text.count(anchor) == 2
    text = text.replace(anchor, 'hc.managed.max_direct_size  = block_size;', 1)
    text = text.replace(anchor, 'hc.managed.max_direct_size  = src_cap;', 1)
    old = '    hsize_t       src_count, dst_count;'
    assert text.count(old) == 1
    text = text.replace(old, '    hsize_t       src_count, dst_count, src_cap;')
    anchor = '''    if (H5M_native_storage_open(src, info, &src_heap, &src_tree) < 0)
        HGOTO_ERROR(H5E_MAP, H5E_CANTOPENOBJ, FAIL, "can't open source map storage");
'''
    assert text.count(anchor) == 1
    text = text.replace(anchor, anchor + '''    src_cap = H5HF_map_max_direct_size(src_heap);
    if (!H5M__valid_block_size(src_cap))
        HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid stored map heap block cap");
''')
    anchor = '            args->get.args.get_mcpl.mcpl_id = result;'
    assert text.count(anchor) == 1
    text = text.replace(anchor, '''            if (H5M_native_storage_open(map->oloc.file, map->info, &heap, &tree) < 0) {
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't read stored map heap block cap");
            }
            {
                hsize_t stored = H5HF_map_max_direct_size(heap);
                size_t  block_size;
                if (!H5M__valid_block_size(stored)) {
                    HGOTO_ERROR(H5E_MAP, H5E_BADVALUE, FAIL, "invalid stored map heap block cap");
                }
                block_size = (size_t)stored;
                if (H5P_set(plist, MAP_HEAP_OPTION_NAME, &block_size) < 0) {
                    HGOTO_ERROR(H5E_MAP, H5E_CANTSET, FAIL, "can't set stored map heap block cap");
                }
            }
''')
    old = '''            if (H5O_get_create_plist(&map->oloc, plist) < 0) {
                H5I_dec_app_ref(result);
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map creation properties");
            }
'''
    assert text.count(old) == 1
    text = text.replace(old, '''            if (H5O_get_create_plist(&map->oloc, plist) < 0)
                HGOTO_ERROR(H5E_MAP, H5E_CANTGET, FAIL, "can't get map creation properties");
''')
    old = '''    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    if (type)
'''
    assert text.count(old) == 1
    text = text.replace(old, '''    if (heap && H5HF_close(heap) < 0)
        HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map heap");
    if (args->get.get_type == H5VL_MAP_GET_MCPL && result >= 0) {
        if (ret_value < 0) {
            if (H5I_dec_app_ref(result) < 0)
                HDONE_ERROR(H5E_MAP, H5E_CLOSEERROR, FAIL, "can't close map creation properties");
        }
        else
            args->get.args.get_mcpl.mcpl_id = result;
    }
    if (type)
''')
    assert text.count('H5M__valid_block_size(') == 4
    assert text.count('hc.checksum_dblocks         = true;') == 2
    assert text.count('hc.max_man_size             = H5O_FHEAP_MAX_MAN_SIZE;') == 2
    # No lookup, conversion, close or handle-ownership code may change.
    original = (src/'src/H5Mnative.c').read_text()
    for first, last in [('static herr_t\nH5M__operate(', 'static herr_t\nH5M__get('),
                        ('static herr_t\nH5M__convert(', 'H5O_loc_t *\nH5M_native_oloc('),
                        ('herr_t\nH5M_native_close(', 'static H5M_native_t *\nH5M__open_name(')]:
        assert text[text.index(first):text.index(last)] == original[original.index(first):original.index(last)]
    result['H5Mnative.c'] = text
    text = result['H5HF.c'].replace('#include "H5HFpkg.h"', '#include "map_heap_option_internal.h"\n#include "H5HFpkg.h"', 1)
    result['H5HF.c'] = text + ACCESSOR
    return result


def baseline(repo, out, mode):
    src, base = out/'source', out/'base'
    out.mkdir(parents=True, exist_ok=True)
    if not src.exists():
        head = subprocess.check_output(['git','rev-parse','HEAD'], cwd=repo, text=True).strip()
        archive = subprocess.check_output(['git','archive','--format=tar',head], cwd=repo)
        src.mkdir()
        with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
            tar.extractall(src, filter='data')
        save(out/'source-manifest.json', {'head': head, 'files': {
            str(p.relative_to(src)): sha(p) for p in src.rglob('*') if p.is_file() and not p.is_symlink()}})
    run(['cmake','-S',src,'-B',base,'-G','Ninja',f'-DCMAKE_BUILD_TYPE={mode}',
         '-DBUILD_SHARED_LIBS=ON','-DHDF5_ENABLE_MAP_API=ON','-DHDF5_BUILD_CPP_LIB=OFF',
         '-DHDF5_BUILD_FORTRAN=OFF','-DHDF5_BUILD_JAVA=OFF','-DHDF5_BUILD_HL_LIB=OFF',
         '-DHDF5_BUILD_EXAMPLES=OFF','-DHDF5_BUILD_TOOLS=OFF',
         '-DHDF5_ENABLE_ZLIB_SUPPORT=OFF','-DHDF5_ENABLE_SZIP_SUPPORT=OFF'],out/'baseline-configure.txt')
    run(['cmake','--build',base,'--parallel','6','--target','hdf5-shared','native_map',
         'native_map_convert','native_map_policy'],out/'baseline-build.txt')


def commands(base, target):
    return subprocess.check_output(['ninja','-C',str(base),'-t','commands',target],text=True).splitlines()


def prototype(repo, out, *, sources=None):
    base, src, option = out/'base', out/'source', out/'option'
    option.mkdir(exist_ok=True)
    docs = repo/'docs/native-map-bench'
    for name in ('map_heap_option.h',):
        (option/name).write_bytes((docs/name).read_bytes())
    (option/'map_heap_option_internal.h').write_text('#include "H5HFprivate.h"\nH5_DLL hsize_t H5HF_map_max_direct_size(const H5HF_t *heap);\n')
    changed = transform(src) if sources is None else sources
    objects = {}
    for name, text in changed.items():
        original = (src/'src'/name).read_text()
        generated = option/name; generated.write_text(text)
        (option/(name+'.diff')).write_text(''.join(difflib.unified_diff(
            original.splitlines(True), text.splitlines(True), fromfile='baseline/'+name,tofile='option/'+name)))
        obj = f'src/CMakeFiles/hdf5-shared.dir/{name}.o'
        cmd = shlex.split(next(line for line in commands(base,obj) if ' -c ' in line and name in line))
        cleaned=[]; i=0
        while i < len(cmd):
            arg=cmd[i]
            if arg == '-MD': i+=1; continue
            if arg in ('-MT','-MF'): i+=2; continue
            if arg in ('-c','-o'):
                cleaned += [arg,str(generated if arg=='-c' else option/(name+'.o'))]; i+=2; continue
            cleaned.append(arg); i+=1
        cleaned += ['-I'+str(option)]
        run(cleaned,option/(name+'.compile.txt'),cwd=base)
        objects[obj]=str(option/(name+'.o'))
    target = next(p for p in (base/'bin').glob('libhdf5.so.*.*.*') if p.is_file())
    cmd = shlex.split(next(line for line in commands(base,str(target.relative_to(base))) if ' -shared ' in line))
    assert cmd[:2] == [':','&&'] and cmd[-2:]==['&&',':']
    cmd=[x for x in cmd[2:-2] if not x.startswith('-Wl,--dependency-file=')]
    soname = next(x.split(',')[-1] for x in cmd if x.startswith('-Wl,-soname,'))
    cmd[cmd.index('-o')+1]=str(option/soname)
    for old,new in objects.items():
        assert cmd.count(old)==1;cmd[cmd.index(old)]=new
    run(cmd,option/'link.txt',cwd=base)
    if not (option/'libhdf5.so').exists(): (option/'libhdf5.so').symlink_to(soname)
    save(out/'prototype.json',{'soname':soname,'library_sha256':sha(option/soname),
        'baseline_library_sha256':sha(target),'changed_sources':{x:sha(option/x) for x in changed},
        'caps_kib':list(CAPS),'default_bytes':65536,'managed_limit':4096,'checksums':True})
    print('Built explicit creation option; default remains 64 KiB.',flush=True)


def tools(repo,out):
    docs=repo/'docs/native-map-bench'; root=out/'tools';root.mkdir(exist_ok=True)
    for name in ('map_heap_option.h','map_heap_option_bench.c','map_heap_option_check.c','map_heap_option_error_check.c',
                 'map_heap_option_update.c','map_lookup_continuous.c'):
        (root/name).write_bytes((docs/name).read_bytes())
    for name in ('map_lookup_profile.c','map_lookup_profile_check.c'):
        (root/name).write_bytes((out/'source/docs/native-map-bench'/name).read_bytes())
    (root/'map_heap_inspect.c').write_text(INSPECTOR)
    cache=(out/'base/CMakeCache.txt').read_text()
    debug='CMAKE_BUILD_TYPE:STRING=Debug' in cache
    flags=['cc','-O0' if debug else '-O2','-g','-D_POSIX_C_SOURCE=200809L','-DH5_BUILT_AS_DYNAMIC_LIB',
           '-Wall','-Wextra','-Werror','-I'+str(root),'-I'+str(out/'source/src'),'-I'+str(out/'base/src'),
           '-I'+str(out/'source/src/H5FDsubfiling')]
    if not debug: flags.append('-DNDEBUG')
    for source, variant in [('map_heap_option_bench','option'),('map_heap_option_check','option'),
                            ('map_heap_option_error_check','option'),('map_heap_option_update','option'),('map_lookup_continuous','baseline'),
                            ('map_lookup_profile','baseline'),('map_lookup_profile_check','baseline'),
                            ('map_heap_inspect','baseline')]:
        libdir=out/'option' if variant=='option' else out/'base/bin'
        run(flags+[str(root/(source+'.c')),'-L'+str(libdir),'-Wl,-rpath,'+str(libdir),
                   '-lhdf5','-lm','-ldl','-o',root/source],root/(source+'.compile.txt'))
    save(root/'hashes.json',{p.name:sha(p) for p in root.iterdir() if p.is_file() and p.suffix not in ('.txt','.json')})
    print('Compiled experiment tools against fresh baseline headers.',flush=True)


def fixture(out,cap,n,value):
    return out/'fixtures'/f'cap{cap}-n{n}-v{value}.h5'


def workloads():
    return [(10000,64),(100000,64),(1000,1),(1000,4088),(1000,4089)]


def generate(out):
    (out/'fixtures').mkdir(exist_ok=True)
    for cap in CAPS:
        for n,value in workloads():
            path=fixture(out,cap,n,value)
            run([out/'tools/map_heap_option_bench','build',path,n,value],
                out/'generate'/f'cap{cap}-n{n}-v{value}.txt',env=env_for(out,cap=0 if cap==64 else cap))
        print('Generated cap',cap,flush=True)
    # An explicitly requested 64 KiB map and an untouched-library default map.
    for label,variant,binary,cap in [('explicit64','option','map_heap_option_bench',64),
                                    ('baseline','baseline','map_lookup_profile',0)]:
        run([out/'tools'/binary,'build',out/'fixtures'/(label+'.h5'),10000,64],
            out/'generate'/(label+'.txt'),env=env_for(out,variant,cap))
    save(out/'fixtures.json',{str(p.relative_to(out)): {'sha256':sha(p),'bytes':p.stat().st_size}
                             for p in (out/'fixtures').glob('*.h5')})


def check(out):
    observations=[]
    for variant in ('baseline','option'):
        env=env_for(out,variant)
        for name in ('native_map','native_map_convert','native_map_policy'):
            directory=out/'checks'/variant/name;directory.mkdir(parents=True,exist_ok=True)
            text=run([out/'base/bin'/name],directory/'run.txt',cwd=directory,env=env)
            assert 'All' in text and 'passed' in text
        loaded=run(['ldd',out/'tools/map_lookup_profile'],out/'checks'/variant/'loaded.txt',env=env)
        expected=str(out/'option' if variant=='option' else out/'base/bin')
        assert expected in loaded
    directory=out/'checks/option/property';directory.mkdir(parents=True,exist_ok=True)
    run([out/'tools/map_heap_option_check'],directory/'run.txt',cwd=directory,env=env_for(out))
    for cap in CAPS:
        for n,value in workloads():
            path=fixture(out,cap,n,value)
            info=json.loads(run([out/'tools/map_heap_inspect',path],out/'checks'/f'inspect-{cap}-{n}-{value}.txt',env=env_for(out,'baseline')))
            assert info['max_direct_size']==cap*1024 and info['checksums']==1
            assert info['max_man_size']==4096 and info['id_len']==16 and info['start_block_size']==1024
            assert info['width']==4 and info['max_index']==40
            kind='tiny_objects' if value==1 else 'huge_objects' if value>4088 else 'managed_objects'
            assert info[kind]==n
            observations.append({'cap':cap,'entries':n,'value_bytes':value,**info})
            for variant in ('baseline','option'):
                for op in ('get','exists'):
                    run([out/'tools/map_lookup_profile','lookup',path,n,min(n,1000),2,op,'random',64,value],
                        out/'checks'/f'compatible-{cap}-{n}-{value}-{variant}-{op}.txt',env=env_for(out,variant))
        path=fixture(out,cap,100000,64)
        info=next(x for x in observations if x['cap']==cap and x['entries']==100000)
        raw=bytearray(path.read_bytes());offset=0;blocks=0
        while True:
            offset=raw.find(b'FHDB',offset)
            if offset<0:break
            if raw[offset+4]==0 and struct.unpack_from('<Q',raw,offset+5)[0]==info['heap_addr']:
                raw[offset+info['direct_overhead']-4]^=1;blocks+=1
            offset+=4
        assert blocks>0
        corrupt=out/'checks'/f'corrupt-cap{cap}.h5';corrupt.write_bytes(raw)
        for variant in ('baseline','option'):
            text=run([out/'tools/map_lookup_profile','lookup',corrupt,100000,1,1,'get','same',0,64],
                     out/'checks'/f'corrupt-{cap}-{variant}.txt',env=env_for(out,variant),expected=2)
            assert 'incorrect metadata checksum after all read attempts' in text
        info['damaged_direct_blocks']=blocks
    for name in ('baseline','explicit64'):
        info=json.loads(run([out/'tools/map_heap_inspect',out/'fixtures'/(name+'.h5')],
                            out/'checks'/(name+'-inspect.txt'),env=env_for(out)))
        assert info['max_direct_size']==65536 and info['checksums']==1
        run([out/'tools/map_heap_option_bench','lookup',out/'fixtures'/(name+'.h5'),10000,1000,2,
             'get','random',64,64],out/'checks'/(name+'-reader.txt'),env=env_for(out))
    bad_count=0
    for variant in ('baseline','option'):
        for op in ('get','exists'):
            for pattern in ('same','random'):
                argv=[out/'tools/map_lookup_profile_check','lookup',fixture(out,8,10000,64),10000,7,3,op,pattern,0,64]
                run(argv,out/'checks'/f'harness-{variant}-{op}-{pattern}.txt',env=env_for(out,variant))
                for index in range(21):
                    env=env_for(out,variant);env['LOOKUP_CHECK_BAD_AT']=str(index)
                    text=run(argv,out/'checks'/f'bad-{variant}-{op}-{pattern}-{index}.txt',env=env,expected=2)
                    assert ('FAILED memcmp(exp, got + i * val_len, val_len) == 0' in text if op=='get' else 'FAILED exs[i]' in text)
                    bad_count+=1
    save(out/'storage.json',observations)
    leftovers=list((out/'checks/option/property').glob('*.h5'))
    assert not leftovers
    save(out/'checks-passed.json',{'saved_output_negative_controls':bad_count,'fixtures':len(observations),
                                  'geometry_checked_with_normal_tags':True,'both_readers':True})
    print('Correctness, compatibility, property and checksum checks passed.',flush=True)


def parse(text,op,lookups,pattern='random',control='option'):
    rows=[]
    for line in text.splitlines():
        if line.startswith('op='):
            row=dict(re.findall(r'(\w+)=([^\s]+)',line))
            assert row['op']==op and row['pattern']==pattern and row['verified']=='yes' and int(row['lookups'])==lookups
            rows.append({k:float(row[k]) for k in ('per_op','mdc_hit_rate','mdc_max','mdc_cur','mdc_entries')})
    assert len(rows)==4
    if control=='option':
        assert 'epoch_reset_requests=4 real_resets=1' in text
    else:
        # map_lookup_continuous.c has no epoch_reset_requests line; it checks its own counter.
        assert 'epoch_reset_requests' not in text
        assert 'Epoch control verified: real_resets=1 skipped_resets=3' in text
    return rows


def rotation(trial):
    order=list(CAPS[trial%4:]+CAPS[:trial%4])
    if (trial//4)%2:order.reverse()
    return order


def timings(out, n, value, cache, op, pattern, trials, stop):
    assert (out/'checks-passed.json').exists()
    lookups=20000 if n>=10000 else 5000
    cpu=min(os.sched_getaffinity(0))
    for trial in range(min(trials,stop)):
        # Rotate all caps to distribute placement, then reverse on odd cycles.
        for cap in rotation(trial):
            log=out/'timings'/f'n{n}-v{value}-c{cache}-{op}-{pattern}-t{trial}-cap{cap}.txt'
            text=run(['taskset','-c',cpu,out/'tools/map_heap_option_bench','lookup',fixture(out,cap,n,value),
                      n,lookups,4,op,pattern,cache,value],log,env=env_for(out))
            parse(text,op,lookups,pattern)
        print(f'n={n} value={value} cache={cache} {op} {pattern} trial={trial+1} complete',flush=True)


UPDATES=20000


def parse_update(text,n=100000,updates=UPDATES):
    rows=[]
    for line in text.splitlines():
        if line.startswith('op=update'):
            row=dict(re.findall(r'(\w+)=([^\s]+)',line))
            assert row['verified']=='yes' and int(row['updates'])==updates and int(row['entries'])==n
            assert int(row['keys_verified'])==n and int(row['changed'])==int(row['distinct'])>0
            assert row['real_resets']=='1'
            rows.append({k:float(row[k]) for k in ('per_op','total','flush_s','close_s','open_s','bytes_before',
                                                    'bytes_after','mdc_hit_rate','mdc_max','mdc_cur','mdc_entries','distinct')})
    assert len(rows)==1
    return rows[0]


def updates(out,cache,trials,stop):
    assert (out/'checks-passed.json').exists()
    cpu=min(os.sched_getaffinity(0));directory=out/'updates';directory.mkdir(exist_ok=True)
    digests={name:entry['sha256'] for name,entry in json.loads((out/'fixtures.json').read_text()).items()}
    for trial in range(min(trials,stop)):
        for cap in rotation(trial):
            log=directory/f'n100000-v64-c{cache}-update-t{trial}-cap{cap}.txt'
            copy=log.with_suffix('.h5');source=fixture(out,cap,100000,64)
            receipt=log.with_suffix(log.suffix+'.json')
            if not receipt.exists() and not log.exists():
                key=str(source.relative_to(out));assert sha(source)==digests[key]
                shutil.copyfile(source,copy)
                with copy.open('rb') as stream:
                    os.fsync(stream.fileno())
                save(copy.with_suffix('.h5.copy.json'),{'source':key,'source_sha256':digests[key],
                                                        'copy':copy.name,'copy_sha256':sha(copy),
                                                        'copy_fsynced':True})
                assert sha(copy)==digests[key]
            text=run(['taskset','-c',cpu,out/'tools/map_heap_option_update','update',copy,100000,UPDATES,cache,64],
                     log,env=env_for(out))
            parse_update(text)
        print(f'updates cache={cache} trial={trial+1} complete',flush=True)


def parity(out,trials,stop):
    """Same continuous-wrapper executable, baseline library versus option library, default 64 KiB fixture."""
    assert (out/'checks-passed.json').exists()
    cpu=min(os.sched_getaffinity(0));directory=out/'parity';directory.mkdir(exist_ok=True)
    for variant in ('baseline','option'):
        loaded=run(['ldd',out/'tools/map_lookup_continuous'],directory/f'loaded-{variant}.txt',env=env_for(out,variant))
        assert str(out/'option' if variant=='option' else out/'base/bin') in loaded
    path=fixture(out,64,100000,64)
    for trial in range(min(trials,stop)):
        for cache in (0,64):
            for op in ('get','exists'):
                for variant in (('baseline','option') if (trial+cache//64+(op=='exists'))%2==0 else ('option','baseline')):
                    log=directory/f'n100000-v64-c{cache}-{op}-t{trial}-{variant}.txt'
                    text=run(['taskset','-c',cpu,out/'tools/map_lookup_continuous','lookup',path,100000,20000,4,op,
                              'random',cache,64],log,env=env_for(out,variant))
                    parse(text,op,20000,'random','continuous')
        print(f'parity trial={trial+1} complete',flush=True)


def creation(out,trials):
    cpu=min(os.sched_getaffinity(0));directory=out/'creation';directory.mkdir(exist_ok=True)
    for trial in range(trials):
        order=CAPS if trial%2==0 else CAPS[::-1]
        for cap in order:
            path=directory/f't{trial}-cap{cap}.h5'
            run(['taskset','-c',cpu,out/'tools/map_heap_option_bench','build',path,100000,64],
                directory/f't{trial}-cap{cap}.txt',env=env_for(out,cap=0 if cap==64 else cap))
            run([out/'tools/map_lookup_profile','lookup',path,100000,1000,1,'get','random',64,64],
                directory/f't{trial}-cap{cap}-verify.txt',env=env_for(out,'baseline'))
        print('Creation trial',trial+1,'complete',flush=True)


def measurement_text(out, path, executable, args, variant='option', cap=0):
    """Read a timed measurement only after its complete receipt is verified."""
    assert path.suffix == '.txt'
    receipt = path.with_suffix(path.suffix + '.json')
    assert receipt.is_file(), f"missing measurement receipt: {receipt}"
    record = json.loads(receipt.read_text())
    recorded_cpu = record['argv'][2]
    assert isinstance(recorded_cpu, str) and re.fullmatch(r'[0-9]+', recorded_cpu)
    manifest = out/'measurement-manifest.json'
    if manifest.exists():
        assert recorded_cpu == str(json.loads(manifest.read_text())['pinned_cpu'])
    expected = ['taskset', '-c', recorded_cpu, str(out/'tools'/executable), *map(str, args)]
    assert record['argv'] == expected and record['cwd'] == 'None' and record['exit_code'] == 0
    assert record['log_sha256'] == sha(path)
    assert record['binding'] == binding(expected, None, env_for(out, variant, cap))
    return path.read_text()


def cleanup_check(repo, out):
    """Rebuild only the prototype objects and isolate the getter cleanup control."""
    old_manifest = json.loads((out/'prototype.json').read_text())
    old_library = out/'option'/old_manifest['soname']
    original_sha = sha(old_library)
    assert original_sha == old_manifest['library_sha256']
    newroot = out/'cleanup-validation'
    newroot.mkdir(exist_ok=True)
    for name in ('source', 'base'):
        link = newroot/name
        if not link.exists() and not link.is_symlink():
            link.symlink_to(out/name)
        assert link.resolve() == (out/name).resolve()
    # This historical control must isolate the getter repair, not apply today's MCPL changes.
    sources = {}
    for name in CHANGED:
        path = out/'option'/name
        assert sha(path) == old_manifest['changed_sources'][name]
        sources[name] = path.read_text()
    sources['H5Mnative.c'] = transform(out/'source')['H5Mnative.c']
    prototype(repo, newroot, sources=sources)
    old_getter = (out/'option/H5Mnative.c').read_text()
    new_getter = (newroot/'option/H5Mnative.c').read_text()
    getter = 'static herr_t\nH5M__get('
    iterate = 'static herr_t\nH5M__iterate('
    assert old_getter[:old_getter.index(getter)] == new_getter[:new_getter.index(getter)]
    assert old_getter[old_getter.index(iterate):] == new_getter[new_getter.index(iterate):]
    assert old_getter != new_getter
    assert sha(out/'option/H5HF.c') == sha(newroot/'option/H5HF.c')
    assert sha(out/'option/H5Pmcpl.c') == sha(newroot/'option/H5Pmcpl.c')
    tools(repo, newroot)
    for name in ('native_map', 'native_map_convert', 'native_map_policy'):
        directory = newroot/'checks'/name
        directory.mkdir(parents=True, exist_ok=True)
        text = run([out/'base/bin'/name], directory/'run.txt', cwd=directory, env=env_for(newroot))
        assert 'All' in text and 'passed' in text
    for name in ('map_heap_option_check', 'map_heap_option_error_check'):
        directory = newroot/'checks'/name
        directory.mkdir(parents=True)
        text = run([newroot/'tools'/name], directory/'run.txt', cwd=directory, env=env_for(newroot))
        if name == 'map_heap_option_error_check':
            assert 'All six getter close-failure controls passed' in text
    control = newroot/'checks'/'old-option-control'
    control.mkdir(parents=True, exist_ok=True)
    text = run([newroot/'tools/map_heap_option_error_check'], control/'run.txt', cwd=control,
               env=env_for(out), expected=2)
    assert 'FAILED after == before' in text
    assert sha(old_library) == original_sha
    new_manifest = json.loads((newroot/'prototype.json').read_text())
    save(newroot/'checks-passed.json', {
        'only_getter_changed': True,
        'original_timing_library_intact': True,
        'fault_control_detected_old_leak': True,
        'new_library_sha256': new_manifest['library_sha256'],
    })


def audit(out):
    manifest=json.loads((out/'source-manifest.json').read_text())
    assert all(sha(out/'source'/name)==digest for name,digest in manifest['files'].items())
    prototype_manifest=json.loads((out/'prototype.json').read_text())
    assert sha(out/'option'/prototype_manifest['soname'])==prototype_manifest['library_sha256']
    assert all(sha(out/'option'/name)==digest for name,digest in prototype_manifest['changed_sources'].items())
    assert all(sha(out/'tools'/name)==digest for name,digest in json.loads((out/'tools/hashes.json').read_text()).items())
    assert all(sha(out/name)==entry['sha256'] for name,entry in json.loads((out/'fixtures.json').read_text()).items())
    receipts=0
    for path in out.rglob('*.txt.json'):
        record=json.loads(path.read_text());assert sha(path.with_suffix(''))==record['log_sha256'];receipts+=1
    cases={}
    for path in sorted((out/'timings').glob('*.txt')):
        m=re.fullmatch(r'n(\d+)-v(\d+)-c(\d+)-(get|exists)-(same|random)-t(\d+)-cap(\d+)\.txt',path.name)
        assert m
        n,value,cache,op,pattern,trial,cap=m.groups();n,value,cache,trial,cap=map(int,(n,value,cache,trial,cap))
        args=['lookup',fixture(out,cap,n,value),n,20000 if n>=10000 else 5000,4,op,pattern,cache,value]
        rows=parse(measurement_text(out,path,'map_heap_option_bench',args),op,20000 if n>=10000 else 5000,pattern)
        cases.setdefault((n,value,cache,op,pattern),{}).setdefault(trial,{})[cap]=rows
    matrix_path=out/'lookup-matrix.json'
    if matrix_path.exists():
        matrix=json.loads(matrix_path.read_text())
        expected=set(cases)
        recorded={tuple(row) for row in matrix['matrix']}
        assert recorded == expected
        assert all(len(data) == matrix['trials'] for data in cases.values())
        assert matrix['caps_kib'] == list(CAPS) and matrix['passes'] == 4
    summary=[];processes=0;calls=0
    for key,data in sorted(cases.items()):
        n,value,cache,op,pattern=key
        assert sorted(data)==list(range(len(data))) and all(set(x)==set(CAPS) for x in data.values())
        processes+=len(data)*4;calls+=len(data)*4*4*(20000 if n>=10000 else 5000)
        for cap in CAPS:
            metrics={}
            for label,selector in [(f'pass{p+1}',lambda r,p=p:r[p]['per_op']) for p in range(4)]+[
                    ('all4',lambda r:statistics.mean(x['per_op'] for x in r)),
                    ('later',lambda r:statistics.median(x['per_op'] for x in r[1:]))]:
                original=[selector(data[t][64]) for t in data];candidate=[selector(data[t][cap]) for t in data]
                delta=[100*(b/a-1) for a,b in zip(original,candidate)]
                metrics[label]={'baseline_us':statistics.median(original),'candidate_us':statistics.median(candidate),
                    'paired_change_pct':statistics.median(delta),'min_pct':min(delta),'max_pct':max(delta),
                    'faster_pairs':sum(x<0 for x in delta)}
            metrics['last_hit_rates']=[data[t][cap][-1]['mdc_hit_rate'] for t in data]
            metrics['last_resident_bytes']=[data[t][cap][-1]['mdc_cur'] for t in data]
            summary.append({'entries':n,'value_bytes':value,'cache_mib':cache,'op':op,'pattern':pattern,'cap_kib':cap,
                            'trials':len(data),'metrics':metrics})
    save(out/'summary.json',summary)
    update_rows={}
    for path in sorted((out/'updates').glob('n*.txt')) if (out/'updates').exists() else []:
        m=re.fullmatch(r'n100000-v64-c(\d+)-update-t(\d+)-cap(\d+)\.txt',path.name)
        assert m
        cache,trial,cap=map(int,m.groups())
        copy=path.with_suffix('.h5');source=fixture(out,cap,100000,64)
        copy_record=json.loads(copy.with_suffix('.h5.copy.json').read_text())
        assert copy_record['source'] == str(source.relative_to(out)) and copy_record['copy'] == copy.name
        assert copy_record['copy_fsynced'] is True
        assert copy_record['source_sha256'] == copy_record['copy_sha256'] == sha(source)
        args=['update',copy,100000,UPDATES,cache,64]
        update_rows.setdefault(cache,{}).setdefault(trial,{})[cap]=parse_update(
            measurement_text(out,path,'map_heap_option_update',args))
    update_summary=[]
    for cache,data in sorted(update_rows.items()):
        assert sorted(data)==list(range(len(data))) and all(set(x)==set(CAPS) for x in data.values())
        for cap in CAPS:
            delta=[100*(data[t][cap]['per_op']/data[t][64]['per_op']-1) for t in data]
            med=lambda k:statistics.median(data[t][cap][k] for t in data)
            update_summary.append({'cache_mib':cache,'cap_kib':cap,'trials':len(data),
                'per_op_us_median':med('per_op'),'paired_cap64_per_op_change_pct':statistics.median(delta),
                'min_pct':min(delta),'max_pct':max(delta),'faster_pairs':sum(x<0 for x in delta),
                'flush_s_median':med('flush_s'),'close_s_median':med('close_s'),
                'bytes_before_median':med('bytes_before'),'bytes_after_median':med('bytes_after')})
    save(out/'update-summary.json',update_summary)
    parity_rows={}
    for path in sorted((out/'parity').glob('n*.txt')) if (out/'parity').exists() else []:
        m=re.fullmatch(r'n100000-v64-c(\d+)-(get|exists)-t(\d+)-(baseline|option)\.txt',path.name)
        assert m
        cache,op,trial,variant=m.groups()
        args=['lookup',fixture(out,64,100000,64),100000,20000,4,op,'random',cache,64]
        parity_rows.setdefault((int(cache),op),{}).setdefault(int(trial),{})[variant]=parse(
            measurement_text(out,path,'map_lookup_continuous',args,variant),op,20000,'random','continuous')
    parity_summary=[]
    for (cache,op),data in sorted(parity_rows.items()):
        assert sorted(data)==list(range(len(data))) and all(set(x)=={'baseline','option'} for x in data.values())
        metrics={}
        for label,selector in [(f'pass{p+1}',lambda r,p=p:r[p]['per_op']) for p in range(4)]+[
                ('all4',lambda r:statistics.mean(x['per_op'] for x in r))]:
            delta=[100*(selector(data[t]['option'])/selector(data[t]['baseline'])-1) for t in data]
            metrics[label]={'paired_change_pct':statistics.median(delta),'min_pct':min(delta),'max_pct':max(delta),
                            'faster_pairs':sum(x<0 for x in delta)}
        parity_summary.append({'entries':100000,'value_bytes':64,'cache_mib':cache,'op':op,'trials':len(data),'metrics':metrics})
    save(out/'parity-summary.json',parity_summary)
    creation_rows=[]
    for cap in CAPS:
        paths=sorted((out/'creation').glob(f't*-cap{cap}.txt')) if (out/'creation').exists() else []
        times=[]
        for path in paths:
            trial=int(re.fullmatch(r't(\d+)-cap\d+\.txt',path.name)[1])
            args=['build',path.with_suffix('.h5'),100000,64]
            text=measurement_text(out,path,'map_heap_option_bench',args,cap=0 if cap==64 else cap)
            times.append(float(re.search(r'entries=100000 in ([0-9.]+) s',text)[1]))
        creation_rows.append({'cap':cap,'trials':len(times),'seconds':times,
                              'median_seconds':statistics.median(times) if times else None,
                              'fixture_bytes':fixture(out,cap,100000,64).stat().st_size})
    save(out/'creation-summary.json',creation_rows)
    result={'head':manifest['head'],'source_files_verified':len(manifest['files']),'receipt_logs_verified':receipts,
            'native_timing_processes':processes,'native_passes':processes*4,'timed_calls':calls,
            'cases':len(cases),'update_cases':len(update_summary),'parity_cases':len(parity_summary),
            'all_source_and_fixture_hashes_intact':True,'measurement_receipts_required':True}
    save(out/'audit-passed.json',result);print(json.dumps(result,indent=2))


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('stage',choices=('baseline','prototype','tools','generate','check','timings','creation','updates','parity','audit','cleanup-check'))
    p.add_argument('--output',type=Path,required=True);p.add_argument('--mode',choices=('Debug','RelWithDebInfo'),default='RelWithDebInfo')
    p.add_argument('--entries',type=int,default=100000);p.add_argument('--value',type=int,default=64)
    p.add_argument('--cache',type=int,choices=(0,1,4,64),default=0);p.add_argument('--operation',choices=('get','exists'),default='get')
    p.add_argument('--pattern',choices=('random','same'),default='random')
    p.add_argument('--trials',type=int,default=6);p.add_argument('--trial-stop',type=int,default=100)
    a=p.parse_args();repo=Path(__file__).resolve().parents[2];out=a.output.resolve()
    if out.is_relative_to(repo):p.error('output must be outside the checkout')
    if not 1<=a.trials<=20:p.error('trials must be 1..20')
    if a.stage=='baseline':baseline(repo,out,a.mode)
    elif a.stage=='prototype':prototype(repo,out)
    elif a.stage=='tools':tools(repo,out)
    elif a.stage=='generate':generate(out)
    elif a.stage=='check':check(out)
    elif a.stage=='timings':timings(out,a.entries,a.value,a.cache,a.operation,a.pattern,a.trials,a.trial_stop)
    elif a.stage=='updates':updates(out,a.cache,a.trials,a.trial_stop)
    elif a.stage=='parity':parity(out,a.trials,a.trial_stop)
    elif a.stage=='creation':creation(out,a.trials)
    elif a.stage=='cleanup-check':cleanup_check(repo,out)
    else:audit(out)

if __name__=='__main__':main()
